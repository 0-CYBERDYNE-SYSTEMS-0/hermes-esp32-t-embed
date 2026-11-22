/* ESP32-S3 burst SDR over native USB Serial/JTAG and UART0. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "driver/usb_serial_jtag.h"
#include "esp_cpu.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_phy_cert_test.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "heap_memory_layout.h"
#include "nvs_flash.h"
#include "soc/soc.h"

#include "burst_serial.h"
#include "rx_tuning.h"
#include "ring_capture.h"
#if CONFIG_ESP_SDR_T_EMBED_UI
#include "t_embed_ui.h"
#endif
#ifdef ESP_SDR_T_EMBED_APPS
#include "esp_system.h"
#include "t_embed_apps.h"
#include "t_embed_sdlog.h"
#include "t_embed_wifisniff.h"

#include <dirent.h>
#include <sys/stat.h>
#endif

/* Vendor S3 adctrig uses the 64 KiB aperture at 0x3fcd0000 (MAC_DUMP_USAGE=4).
 * The continuous ring also uses the two banks below it. Keep all three, in
 * both DRAM and IRAM aliases, out of the heap and static sections. */
SOC_RESERVE_MEMORY_REGION(RING_BANK_BASE, RING_BANK_END, s3_rf_dump);
#define IQ_WORDS 16380u
#define IQ_BUFFER ((uint32_t *)0x3fcd0000)
#define SRAM_OWNER_REG 0x600c101cu
extern void adctrig(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
extern void stop_tx_tone(unsigned);
#define phy_stop_tx_tone stop_tx_tone
extern void rom_pbus_workmode(void);
#define phy_pbus_workmode rom_pbus_workmode
extern void rom_pbus_xpd_rx_on(unsigned);
#define phy_pbus_xpd_rx_on rom_pbus_xpd_rx_on
extern void rom_pbus_xpd_tx_off(void);
#define phy_pbus_xpd_tx_off rom_pbus_xpd_tx_off
extern void rom_set_rxclk_en(unsigned);
#define phy_set_rxclk_en rom_set_rxclk_en
extern void set_chanfreq(unsigned,unsigned);
extern void set_rf_freq_offset(unsigned,unsigned,int);
static void s3_tune(unsigned mhz) {
    bool channel=(mhz>=2412 && mhz<=2472 && (mhz-2412)%5==0)||mhz==2484;
    set_chanfreq(channel?mhz:2412,0);
    if(!channel)set_rf_freq_offset(0,mhz,0); /* 40 MHz crystal; direct PLL MHz. */
}

/* Measured PLL lock range of the S3 (VSG60 CW sweep 0.15-6 GHz, 2026-10-01:
 * LO locks 2196-2806 MHz, hard edges, no reception outside). */
#define S3_FREQ_MIN RX_FREQ_MIN
#define S3_FREQ_MAX RX_FREQ_MAX
static unsigned frequency_mhz=2437;
static bool rx_ready;
#ifdef S3_RF_PROBE
static unsigned rx_clock=0;
static unsigned rx_source,rx_mode,rx_flag,rx_wide,rx_prep=3,rx_pack,rx_agc;
#else
enum { rx_source=0,rx_mode=0,rx_flag=0,rx_wide=0,rx_prep=3,rx_pack=0,rx_agc=0 };
#endif
extern void force_rx_gain(unsigned,unsigned,unsigned);
static int rx_filter=-1; /* -1 restores the PHY-calibrated automatic mode. */
extern unsigned rom_chip_i2c_readReg(unsigned,unsigned,unsigned);
extern void rom_chip_i2c_writeReg(unsigned,unsigned,unsigned,unsigned);
/* Apply only around an RX snapshot; restore before any retune. */
static unsigned rx_filter_saved[2];
static void rx_filter_apply(void) {
    for(unsigned j=0;j<2;j++) {
        rx_filter_saved[j]=rom_chip_i2c_readReg(0x67,0,4+j);
        if(rx_filter>=0)rom_chip_i2c_writeReg(0x67,0,4+j,(rx_filter_saved[j]&~63u)|(unsigned)rx_filter);
    }
}
static void rx_filter_restore(void) {
    if(rx_filter>=0)for(unsigned j=0;j<2;j++)rom_chip_i2c_writeReg(0x67,0,4+j,rx_filter_saved[j]);
}
/* Required by the stock RF test archive; no shell is exposed. */
int cmd_parse(char *cmd,char *name,int *argc,char **argv) {
    (void)cmd;(void)name;(void)argc;(void)argv;return -1;
}
#define send_bytes burst_serial_send
static void reply(const char *s) { (void)send_bytes(s,strlen(s)); }

#ifdef ESP_SDR_T_EMBED_APPS
/* Card readback: without it the only way to see a session is to pull the
 * card, which makes field verification impossible and moving a finished
 * session to a host needlessly manual. */
static void sd_list_dir(const char *path, unsigned depth) {
    DIR *dir = opendir(path);
    if (!dir) {
        reply("ERR dir\n");
        return;
    }
    struct dirent *entry;
    char child[320];
    char answer[400];
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        struct stat st;
        if (stat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            snprintf(answer, sizeof(answer), "DIR %s\n", child);
            reply(answer);
            if (depth < 2u) sd_list_dir(child, depth + 1u);
        } else {
            snprintf(answer, sizeof(answer), "FILE %s %u\n", child, (unsigned)st.st_size);
            reply(answer);
        }
    }
    closedir(dir);
}

static void sd_send_file(const char *path) {
    if (strncmp(path, "/sdcard/", 8) || strstr(path, "..")) {
        reply("ERR path\n");
        return;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        reply("ERR open\n");
        return;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        reply("ERR seek\n");
        return;
    }
    long size = ftell(file);
    rewind(file);
    char header[64];
    snprintf(header, sizeof(header), "FILE %ld\n", size);
    reply(header);
    bool ok = true;
    uint8_t chunk[512];
    size_t got;
    while (ok && (got = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        ok = send_bytes(chunk, got);
    }
    fclose(file);
    if (ok) reply("END\n");
}
#endif
#include "burst_gain.h"
#include "burst_limits.h"

static void prepare_rx(void) {
    if(rx_ready)return;
    if(rx_prep==1){esp_wifi_set_channel(1,WIFI_SECOND_CHAN_NONE);force_rx_gain(1,55,0);rx_ready=true;return;}
    if(rx_prep==2){esp_wifi_set_channel(1,WIFI_SECOND_CHAN_NONE);rx_ready=true;return;}
    s3_tune(frequency_mhz);
    phy_stop_tx_tone(1);
    phy_pbus_workmode();
    phy_pbus_xpd_tx_off();
    phy_pbus_xpd_rx_on(1);
    phy_set_rxclk_en(1);
    gain_apply();
    rx_ready=true;
}
#include "filter_probe.h"

static size_t packed_size(unsigned n) { return (n*20u+7u)/8u; }
/* Two complete IQ10 samples occupy five bytes; an odd tail occupies three. */
static void pack_iq(unsigned n) {
    uint8_t *p=(uint8_t *)IQ_BUFFER;
    for(unsigned j=0;j<n;j+=2,p+=5) {
        uint32_t a=IQ_BUFFER[j]&0xfffffu;
        uint32_t b=j+1<n?IQ_BUFFER[j+1]&0xfffffu:0;
        p[0]=a;p[1]=a>>8;p[2]=(a>>16)|(b<<4);
        if(j+1<n){p[3]=b>>4;p[4]=b>>12;}
    }
}

/* IQ8 is signed two's complement I then Q. Retain each IQ10 field's
 * upper eight bits (arithmetic truncation). */
static void pack_iq8(unsigned n) {
    uint8_t *p=(uint8_t *)IQ_BUFFER;
    for(unsigned j=0;j<n;j++) {
        uint32_t w=IQ_BUFFER[j];p[2*j]=(w>>2)&255;p[2*j+1]=(w>>12)&255;
    }
}

static size_t wire_size(unsigned n,unsigned format) {
    return format==16?n*2:format==20?packed_size(n):n*4;
}
#ifdef SAMPLE_RATE_PROBE
/* Volatile, bounded dump-clock/source investigation; excluded from releases. */
static unsigned probe_source,probe_clock,probe_adc=4;
extern void rom_dac_rate_set(unsigned);
static bool probe_capture;
#endif
/* Marks / labels owned by the SDR app's logging path. */
#ifdef ESP_SDR_T_EMBED_APPS
static bool capture_to_card;
static char capture_label[24] = "iq";
/* Reply JSON goes through one PSRAM scratch buffer: the SRAM guard leaves no
 * room for reply-sized statics (the first build with them was 1200 bytes over
 * the BSS limit), and the stack is safer left for the frame paths. */
#define REPLY_SCRATCH_CAP 1024u
static char *reply_scratch;
static int t_embed_gain_arg(void) {
    return gain_mode == GAIN_HARDWARE ? -1 : (int)gain_code;
}
static void t_embed_sdlog_event_hook(unsigned khz, const char *level,
                                     unsigned reason, int over_floor) {
    t_embed_sdlog_note_event(khz, level, reason, over_floor);
}
#endif

static bool capture(unsigned n,unsigned divider,unsigned format) {
    if(divider!=0 && divider!=1 && divider!=6){reply("ERR rate\n");return false;}
    prepare_rx();

    for(unsigned j=0;j<n;j++)IQ_BUFFER[j]=0xa5a0055au;
    rx_filter_apply();
#ifdef SAMPLE_RATE_PROBE
    unsigned adc_saved=rom_chip_i2c_readReg(0x66,0,4);
    if(probe_adc<4)rom_chip_i2c_writeReg(0x66,0,4,(adc_saved&~12u)|(probe_adc<<2));
#endif
    uint32_t owner=REG_READ(SRAM_OWNER_REG);
    int64_t start=esp_timer_get_time();
    REG_WRITE(0x60033d5c,0);
    REG_WRITE(0x60033d90,rx_pack|((rx_pack+1)<<6)|((rx_pack+2)<<12)|((rx_pack+3)<<18)|(rx_agc<<24));
    REG_WRITE(SRAM_OWNER_REG,(owner&~15u)|4u);
    /* Native dump clocks verified with B210: bit15 halves 80 to 40 MS/s;
     * bit16 selects the 16 MS/s hardware path. No software resampling. */
    uint32_t rate_bits=divider==1?(1u<<15):divider==6?(1u<<16):0;
    uint32_t ctrl=0x80000000u|rate_bits|(rx_wide<<17)|(rx_flag<<16)|(rx_source<<20)|(rx_mode<<28)|n;
#ifdef S3_RF_PROBE
    ctrl|=rx_clock<<15;
#endif
#ifdef SAMPLE_RATE_PROBE
    if(probe_capture)ctrl=(ctrl&~0x7ff38000u)|(probe_source<<20)|(probe_clock<<15);
#endif
    REG_WRITE(0x60033d5c,ctrl);
    REG_WRITE(0x60033d5c,ctrl|(1u<<19));
    REG_WRITE(0x60033d5c,ctrl);
    while(!(REG_READ(0x60033d5c)&(1u<<18)) && esp_timer_get_time()-start<20000){}
    bool done=(REG_READ(0x60033d5c)&(1u<<18))!=0;
    uint32_t elapsed=esp_timer_get_time()-start;
    REG_WRITE(0x60033d5c,0);
    REG_WRITE(SRAM_OWNER_REG,owner);
    rx_filter_restore();
#ifdef SAMPLE_RATE_PROBE
    if(probe_adc<4)rom_chip_i2c_writeReg(0x66,0,4,adc_saved);
#endif
    if(!done){reply("ERR capture_timeout\n");return false;}
    for(unsigned j=0;j<n;j++) {
        if(IQ_BUFFER[j]==0xa5a0055au){reply("ERR capture_timeout\n");return false;}
    }
    size_t bytes=wire_size(n,format);
    if(format==16)pack_iq8(n);else if(format==20)pack_iq(n);
#ifdef ESP_SDR_T_EMBED_APPS
    if(capture_to_card) {
        bool stored=t_embed_sdlog_write_iq((const uint8_t *)IQ_BUFFER,bytes,n,
                                           divider,frequency_mhz,t_embed_gain_arg(),
                                           capture_label);
        char h[64];
        snprintf(h,sizeof(h),"REC %u %04" PRIx32 " %s\n",n,
                 esp_rom_crc32_le(0,(const uint8_t *)IQ_BUFFER,bytes),
                 stored?"sd":"fail");
        return send_bytes(h,strlen(h));
    }
#endif
    uint32_t crc=esp_rom_crc32_le(0,(const uint8_t *)IQ_BUFFER,bytes);
    char h[96];
    snprintf(h,sizeof(h),"DATA %u %08" PRIx32 " %" PRIu32 "\n",n,crc,elapsed);
    return send_bytes(h,strlen(h)) && send_bytes(IQ_BUFFER,bytes);
}

/* Continuous modes (ring_capture.c). Reports end with one text line:
 * <TAG> status detail units pairs elapsed_us late_max work_max_cycles
 *       frames drops abandoned ffts stopped_by_host */
static void ring_report(const char *tag,const ring_result_t *r) {
    char h[224];
    snprintf(h,sizeof(h),"%s %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu64 " %" PRIu64 " %" PRIu32
             " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %u\n",tag,r->status,r->detail,
             r->units,r->pairs,r->elapsed_us,r->late_max,r->work_max,r->frames,r->drops,r->abandoned,
             r->ffts,(unsigned)r->stopped_by_host);
    reply(h);
}
/* RINGCAP payload: "RINGDATA units rate_hz n0 n1 n2 crc32\n", then the units'
 * raw 32-bit IQ words back to back (gapless), then the RINGCAP report. */
static void ring_send_capture(const ring_result_t *r,unsigned rate) {
    uint32_t crc=0;
    for(unsigned u=0;u<r->units;u++) {
        const uint32_t *p=ring_capture_bank(r->cap[u].bank);
        unsigned first=r->cap[u].first,n=r->cap[u].count,head=RING_PAIRS-first;
        if(head>n)head=n;
        crc=esp_rom_crc32_le(crc,(const uint8_t *)(p+first),head*4);
        crc=esp_rom_crc32_le(crc,(const uint8_t *)p,(n-head)*4);
    }
    char h[128];
    snprintf(h,sizeof(h),"RINGDATA %" PRIu32 " %u %" PRIu32 " %" PRIu32 " %" PRIu32 " %08" PRIx32 "\n",
             r->units,ring_capture_rate_hz(rate),r->cap[0].count,r->units>1?r->cap[1].count:0,
             r->units>2?r->cap[2].count:0,crc);
    reply(h);
    for(unsigned u=0;u<r->units;u++) {
        const uint32_t *p=ring_capture_bank(r->cap[u].bank);
        unsigned first=r->cap[u].first,n=r->cap[u].count,head=RING_PAIRS-first;
        if(head>n)head=n;
        (void)send_bytes(p+first,head*4);
        if(n>head)(void)send_bytes(p,(n-head)*4);
    }
}
static bool ring_command(const char *line) {
    unsigned ms,rate,stride,upf,mode,units,nfft,sflag=0,n;char extra;int k;
    if(!strcmp(line,"DUAL?")){char h[48];snprintf(h,sizeof(h),"DUAL %u %u\n",(unsigned)ring_capture_dual_active()*(ring_capture_assist?1u:2u),(unsigned)ring_capture_core1_alive());reply(h);return true;}
    if(!strcmp(line,"DC?")){char h[16];snprintf(h,sizeof(h),"DC %u\n",ring_capture_dc_mode);reply(h);return true;}
    if(sscanf(line,"DC %u %c",&n,&extra)==1 && n<2){ring_capture_dc_mode=n;reply("OK\n");return true;}
    if(!strcmp(line,"ASSIST?")){char h[48];snprintf(h,sizeof(h),"ASSIST %u %" PRIu32 "\n",(unsigned)ring_capture_assist,ring_capture_c0_blocks);reply(h);return true;}
    if(sscanf(line,"DUAL %u %c",&n,&extra)==1 && n<3){ring_capture_set_dual(n!=0);ring_capture_assist=n==1;reply("OK\n");return true;}
    ring_config_t c={0};
    const char *tag;
    bool usb=burst_serial_port()==BURST_SERIAL_USB;
    if(!strcmp(line,"SPECINFO?")) {
        /* Worker profiles include 512 bins; retain the staged fallback when
         * the worker is unavailable or explicitly disabled. */
        if(ring_capture_dual_active())
            reply("SPECINFO {\"continuous\":true,\"transports\":[\"USB\"],\"profiles\":["
                  "[16000000,6,256,2,1],[16000000,6,512,2,2],[16000000,6,1024,2,4],[16000000,6,2048,3,7],"
                  "[40000000,1,256,5,3],[40000000,1,512,5,5],[40000000,1,1024,5,9],[40000000,1,2048,7,17],"
                  "[80000000,0,256,10,6],[80000000,0,512,12,10],[80000000,0,1024,14,16],[80000000,0,2048,14,30]]}\n");
        else
        reply("SPECINFO {\"continuous\":true,\"transports\":[\"USB\"],\"profiles\":["
              "[16000000,6,256,4,2],[16000000,6,512,6,3],[16000000,6,1024,8,4],[16000000,6,2048,6,8],"
              "[40000000,1,256,12,4],[40000000,1,512,12,6],[40000000,1,1024,18,10],[40000000,1,2048,10,20],"
              "[80000000,0,256,48,8],[80000000,0,512,32,12],[80000000,0,1024,24,16],[80000000,0,2048,16,24]]}\n");
        return true;
    }
    if(!strcmp(line,"RINGINFO?")) {
        /* The ring reserves 192 KiB of SRAM; report what the heap kept. */
        char h[96];
        snprintf(h,sizeof(h),"RINGINFO %u %u %u %u\n",(unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),RING_BANKS,RING_THRESHOLD);
        reply(h);return true;
    }
    if(sscanf(line,"RING %u %u %c",&ms,&rate,&extra)==2) {
        c.mode=RING_MODE_STATS;c.rate=rate;c.duration_ms=ms;tag="RING";
        if(rate!=0 && rate!=1 && rate!=6){reply("ERR rate\n");return true;}
        if((!ms && !usb) || ms>86400000u){reply("ERR args\n");return true;}
    } else if(sscanf(line,"RINGCAP %u %u %c",&units,&rate,&extra)==2) {
        c.mode=RING_MODE_CAPTURE;c.rate=rate;c.capture_units=units;tag="RINGCAP";
        if(rate!=0 && rate!=1 && rate!=6){reply("ERR rate\n");return true;}
        if(!units || units>RING_BANKS){reply("ERR args\n");return true;}
    } else if(!strncmp(line,"SPEC ",5) &&
              (k=sscanf(line,"SPEC %u %u %u %u %u %u %u %c",&ms,&stride,&upf,&mode,&rate,&nfft,&sflag,&extra))>=4 && k<=7) {
        /* Optional 5th field: rate code 6 = 16, 1 = 40, 0 = 80 Msps (default 16). */
        if(k==4)rate=6;
        if(k<6)nfft=256;
        if(!ring_capture_valid_nfft(nfft)){reply("ERR nfft\n");return true;}
        if(rate!=0 && rate!=1 && rate!=6){reply("ERR rate\n");return true;}
        c.mode=RING_MODE_SPEC;c.rate=rate;c.nfft=nfft;c.duration_ms=ms;c.stride=stride;c.units_per_frame=upf;
        c.max_hold=mode==1;c.stats=k>=7&&sflag;tag="SPECEND";
        if(!usb){reply("ERR transport\n");return true;}
        if(!stride || stride>64 || !upf || upf>1000 || mode>1 || sflag>1 || ms>86400000u){reply("ERR args\n");return true;}
        char h[80];
        snprintf(h,sizeof(h),"SPEC %u %u %u %u\n",nfft,ring_capture_rate_hz(rate),RING_THRESHOLD,frequency_mhz);
        reply(h);
    } else return false;
    ring_result_t r;
    prepare_rx();
    rx_filter_apply();
    ring_capture_run(&c,&r);
    rx_filter_restore();
    if(c.mode==RING_MODE_CAPTURE && !r.status)ring_send_capture(&r,rate);
    ring_report(tag,&r);
    return true;
}

static void handle_command(char *line) {
#ifdef ESP_SDR_T_EMBED_APPS
    /* Session persistence. The card is the only artifact that survives a walk:
     * the RAM event ring and the IQ buffer do not. */
    if (!strncmp(line, "WIFI SNIFF", 10)) {
        const char *arg = line + 10;
        while (*arg == ' ') arg++;
        if (!strncmp(arg, "STOP", 4)) {
            t_embed_wifisniff_stop();
            reply("OK WIFI STOP\n");
            return;
        }
        if (!strncmp(arg, "START", 5)) {
            unsigned channel = 0, explicit_channel = 0;
            char extra;
            if (sscanf(arg + 5, " %u %c", &explicit_channel, &extra) == 1 &&
                explicit_channel >= 1u && explicit_channel <= 14u) {
                channel = explicit_channel;
            }
            if (!channel) {
                /* Follow the tuned frequency when it sits on a Wi-Fi channel;
                 * otherwise fall back to the middle of the band. */
                channel = (frequency_mhz >= 2412u && frequency_mhz <= 2472u &&
                           (frequency_mhz - 2412u) % 5u == 0u)
                              ? (frequency_mhz - 2407u) / 5u
                              : 6u;
            }
            char answer[96];
            if (t_embed_wifisniff_start(channel)) {
                snprintf(answer, sizeof(answer), "OK WIFI SNIFF %u %s\n", channel,
                         t_embed_wifisniff_recording() ? "pcap" : "count-only");
            } else {
                snprintf(answer, sizeof(answer), "ERR wifi\n");
            }
            reply(answer);
            return;
        }
        reply("ERR args\n");
        return;
    }
    if (!strcmp(line, "WIFI?")) {
        if (!reply_scratch) { reply("ERR mem\n"); return; }
        t_embed_wifisniff_status_json(reply_scratch, REPLY_SCRATCH_CAP);
        reply(reply_scratch);
        return;
    }
    if (!strcmp(line, "SD?")) {
        if (!reply_scratch) { reply("ERR mem\n"); return; }
        t_embed_sdlog_status_json(reply_scratch, REPLY_SCRATCH_CAP);
        reply(reply_scratch);
        return;
    }
    if (!strcmp(line, "SD MOUNT")) {
        reply(t_embed_sdlog_mount() ? "OK SD\n" : "ERR SD\n");
        return;
    }
    if (!strncmp(line, "SD LS", 5)) {
        char path[300];
        const char *arg = line + 5;
        while (*arg == ' ') arg++;
        const char *session_dir = t_embed_sdlog_dir();
        if (*arg) snprintf(path, sizeof(path), "%s", arg);
        else if (session_dir[0]) snprintf(path, sizeof(path), "%s", session_dir);
        else snprintf(path, sizeof(path), "/sdcard/sigint");
        if (strncmp(path, "/sdcard/", 8) || strstr(path, "..")) {
            reply("ERR path\n");
            return;
        }
        sd_list_dir(path, 0);
        reply("END\n");
        return;
    }
    if (!strncmp(line, "SDFILE ", 7)) {
        char path[300];
        snprintf(path, sizeof(path), "%s", line + 7);
        size_t len = strlen(path);
        while (len && path[len - 1u] == ' ') path[--len] = '\0';
        sd_send_file(path);
        return;
    }
    if (!strcmp(line, "TIME?")) {
        char answer[64];
        long long now = (long long)t_embed_sdlog_now_ms();
        snprintf(answer, sizeof(answer), "TIME %lld %s\n", now,
                 now > 0 ? "host" : "unsynced");
        reply(answer);
        return;
    }
    if (!strncmp(line, "TIME ", 5)) {
        long long ms = 0;
        char extra;
        if (sscanf(line, "TIME %lld %c", &ms, &extra) == 1 && ms > 0 &&
            t_embed_sdlog_set_clock((int64_t)ms)) {
            char answer[64];
            snprintf(answer, sizeof(answer), "OK TIME %lld\n", (long long)ms);
            reply(answer);
        } else {
            reply("ERR time\n");
        }
        return;
    }
    if (!strncmp(line, "LOGRATE ", 8)) {
        unsigned ms = 0;
        char extra;
        if (sscanf(line, "LOGRATE %u %c", &ms, &extra) == 1) {
            t_embed_sdlog_set_interval_ms(ms);
            reply("OK\n");
        } else {
            reply("ERR args\n");
        }
        return;
    }
    if (!strncmp(line, "LOG START", 9)) {
        char label[24] = "session";
        (void)sscanf(line + 9, " %23s", label);
        unsigned nfft = 1024u;
        bool started = t_embed_sdlog_start(label, ring_capture_rate_hz(t_embed_ui_rate_code()),
                                          nfft, frequency_mhz, t_embed_ui_rate_code(),
                                          rx_filter > 0 ? (unsigned)rx_filter : 0u,
                                          t_embed_gain_arg());
        char answer[96];
        if (started)
            snprintf(answer, sizeof(answer), "OK LOG %s\n", t_embed_sdlog_session());
        else
            snprintf(answer, sizeof(answer), "ERR log\n");
        reply(answer);
        return;
    }
    if (!strcmp(line, "LOG STOP")) {
        char answer[96];
        t_embed_sdlog_stop();
        snprintf(answer, sizeof(answer), "OK LOG STOP %lu\n",
                 (unsigned long)t_embed_sdlog_frames_written());
        reply(answer);
        return;
    }
    if (!strncmp(line, "LOGREC", 6)) {
        unsigned samples = 16380u, rate = 6u;
        char label[24] = "iq";
        char extra;
        int fields = sscanf(line + 6, " %u %u %23s %c", &samples, &rate, label, &extra);
        if (fields == 4) { reply("ERR args\n"); return; }
        if (samples < 256u || samples > IQ_WORDS ||
            (rate != 0u && rate != 1u && rate != 6u)) {
            reply("ERR args\n");
            return;
        }
        snprintf(capture_label, sizeof(capture_label), "%s", label);
        capture_to_card = true;
        (void)capture(samples, rate, 16); /* IQ8 -> SigMF ci8; replies REC/ERR */
        capture_to_card = false;
        return;
    }
#endif
#if CONFIG_ESP_SDR_T_EMBED_UI
    if (!strcmp(line, "UI?")) {
        t_embed_ui_stats_t s;
        t_embed_ui_get_stats(&s);
        unsigned span = s.rate_code == 6u ? 16u : s.rate_code == 0u ? 80u : 40u;
        char answer[224];
        snprintf(answer, sizeof(answer),
                 "UI %u %u %u %u %u %u %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %u %u %08" PRIx32 " %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %" PRIu32 " %" PRIu32 "\n",
                 (unsigned)s.ready, (unsigned)s.paused, s.frequency_mhz, span,
                 s.step_mhz, s.nfft, s.screen_frames, s.rf_frames, s.ffts,
                 s.bin_min, s.bin_max, s.bin_checksum, s.frame_age_ms,
                 s.capture_us, s.late_max, s.drops, s.failures);
        reply(answer);
        return;
    }
    if (!strcmp(line, "VIZ?")) {
        /* Duration of the last instrument-view frame, microseconds. */
        t_embed_ui_stats_t s;
        t_embed_ui_get_stats(&s);
        char answer[32];
        snprintf(answer, sizeof(answer), "VIZ %" PRIu32 "\n", s.viz_frame_us);
        reply(answer);
        return;
    }
    if (!strcmp(line, "HUNT?")) {
        if (!reply_scratch) { reply("ERR mem\n"); return; }
        t_embed_ui_hunt_json(reply_scratch, REPLY_SCRATCH_CAP);
        reply(reply_scratch);
        reply("\n");
        return;
    }
    if (!strncmp(line, "VIEW ", 5)) {
        /* D8: same cycle the knob drives, so a host can reproduce a screen. */
        reply(t_embed_ui_set_view(line + 5) ? "OK VIEW\n" : "ERR view\n");
        return;
    }
    if (!strcmp(line, "SHOT?")) {
        /* The panel as last written, so a host can verify the glass instead of
         * trusting a mockup: "SHOT 320 170 RGB565 <bytes>\n" then raw pixels. */
        unsigned w = 0, h = 0;
        size_t n = 0;
        const uint8_t *fb = t_embed_ui_snapshot(&w, &h, &n);
        if (!fb) { reply("ERR shot\n"); return; }
        char header[48];
        int len = snprintf(header, sizeof(header), "SHOT %u %u RGB565 %u\n",
                           w, h, (unsigned)n);
        reply(header);
        (void)len;
        (void)send_bytes((const char *)fb, n);
        reply("\n");
        return;
    }
    if (!strcmp(line, "AUDIT?")) {
        /* D8: the operator action log, newest first. Action names only. */
        if (!reply_scratch) { reply("ERR mem\n"); return; }
        unsigned n = t_embed_ui_audit_text(reply_scratch, REPLY_SCRATCH_CAP, 8u);
        if (!n) {
            reply("AUDIT 0\n");
        } else {
            reply(reply_scratch);
        }
        return;
    }
    if (!strcmp(line, "LOG?")) {
        if (!reply_scratch) { reply("ERR mem\n"); return; }
        t_embed_ui_log_json(reply_scratch, REPLY_SCRATCH_CAP);
        reply(reply_scratch);
        reply("\n");
        return;
    }
    if (!strcmp(line, "BASELINE SAVE")) {
        reply(t_embed_ui_baseline_save() ? "OK\n" : "ERR save\n");
        return;
    }
    if (!strcmp(line, "BASELINE CLEAR")) {
        reply(t_embed_ui_baseline_clear() ? "OK\n" : "ERR clear\n");
        return;
    }
    if (!strcmp(line, "SWEEP")) {
        t_embed_ui_sweep_reset();
        reply("OK\n");
        return;
    }
#endif
    if(!strcmp(line,"TRANSPORT?")) {
        char answer[64];
        snprintf(answer,sizeof(answer),"TRANSPORT %s %u\n",
                 burst_serial_port()==BURST_SERIAL_UART?"UART":"USB",burst_serial_baud());
        reply(answer);return;
    }
#ifdef FILTER_REGISTER_PROBE
        if(filter_probe_command(line))return;
#endif
        if(limits_command(line))return;
        if(gain_command(line))return;
        if(ring_command(line))return;
        unsigned n,rate,crc,repeats;char extra;uint64_t nonce;
        bool iq8=false;
        if(!strncmp(line,"CAP16 ",6)){memcpy(line,"CAP20",5);iq8=true;}
        if(sscanf(line,"SYNC %" SCNu64 " %c",&nonce,&extra)==1) {
            char answer[48];snprintf(answer,sizeof(answer),"SYNC %" PRIu64 "\n",nonce);reply(answer);
        }
        else if(sscanf(line,"RXRUN %u %u %u %u %c",&n,&rate,&repeats,&crc,&extra)==4 &&
                n>=256 && n<=IQ_WORDS && rate<=6 && repeats>0 && repeats<=1000 && (crc==16 || crc==20)) {
            /* Format 16 = IQ8, 20 = IQ10 packed. Each frame
             * is a separate capture, with RF gaps during USB transfer. */
            bool ok=true;
            for(unsigned j=0;j<repeats && ok;j++){ok=capture(n,rate,crc);vTaskDelay(1);}
            if(ok)reply("END\n");
        }
#ifdef SAMPLE_RATE_PROBE
        else if(sscanf(line,"RXPROBE %u %u %c",&n,&rate,&extra)==2 && n<2048 && rate<8) {
            probe_source=n;probe_clock=rate;probe_capture=true;capture(16380,0,20);probe_capture=false;
        }
        else if(sscanf(line,"ADCCLOCK %u %c",&n,&extra)==1 && n<=4) {probe_adc=n;reply("OK\n");}
        else if(!strcmp(line,"ADCCLOCK?")){char h[64];snprintf(h,sizeof(h),"ADC %u\n",rom_chip_i2c_readReg(0x66,0,4));reply(h);}
#endif
        else if(!strcmp(line,"CAPS")) {
            reply("CAPS UARTBAUD RXLIMITS SERIALLEASE "
#if CONFIG_ESP_SDR_UART_ENABLED
                  "DUALSERIAL "
#endif
                  "TUNEEXT RX40 RX16 LPFANA GAIN HWAGC IQ8 RING SPEC SPECN SPECCAPS SPECSTAT DCT\n");
        }
        else if(sscanf(line,"BANDWIDTH %u %c",&n,&extra)==1 && (!n || (n>=RX_BANDWIDTH_MIN && n<=RX_BANDWIDTH_MAX))) {
            rx_filter=rx_bandwidth_dcap(n);reply("OK\n");
        }
        else if(!strcmp(line,"LPF AUTO")){rx_filter=-1;reply("OK\n");}
        else if(sscanf(line,"LPF %u %c",&n,&extra)==1 && n<=63){rx_filter=n;reply("OK\n");}
        else if(!strcmp(line,"LPF?")){
            char answer[80];snprintf(answer,sizeof(answer),"LPF %d %u %u\n",rx_filter,
                rom_chip_i2c_readReg(0x67,0,4)&63,rom_chip_i2c_readReg(0x67,0,5)&63);reply(answer);
        }
#ifdef S3_RF_PROBE
        else if(!strcmp(line,"WORDS?")){char h[120];snprintf(h,sizeof(h),"WORDS %08x %08x %08x %08x OWNER %08x\n",(unsigned)IQ_BUFFER[0],(unsigned)IQ_BUFFER[1],(unsigned)IQ_BUFFER[2],(unsigned)IQ_BUFFER[3],(unsigned)REG_READ(SRAM_OWNER_REG));reply(h);}
        else if(!strcmp(line,"MEMTEST")){for(unsigned j=0;j<IQ_WORDS;j++)IQ_BUFFER[j]=0x12345678u+j;reply("OK\n");}
        else if(sscanf(line,"RXWIDE %u %c",&n,&extra)==1 && n<2){rx_wide=n;reply("OK\n");}
        else if(sscanf(line,"RXPREP %u %c",&n,&extra)==1 && n<4){rx_prep=n;rx_ready=false;reply("OK\n");}
        else if(sscanf(line,"RXPACK %u %u %c",&n,&rate,&extra)==2 && n<=60 && rate<=1){rx_pack=n;rx_agc=rate;reply("OK\n");}
        else if(sscanf(line,"RXSRC %u %c",&n,&extra)==1 && n<256){rx_source=n;reply("OK\n");}
        else if(sscanf(line,"RXMODE %u %c",&n,&extra)==1 && n<8){rx_mode=n;reply("OK\n");}
        else if(sscanf(line,"RXFLAG %u %c",&n,&extra)==1 && n<2){rx_flag=n;reply("OK\n");}
        else if(sscanf(line,"RXCLOCK %u %c",&n,&extra)==1 && n<2){rx_clock=n;reply("OK\n");}
        else if(!strcmp(line,"RXREGS?")){
            for(unsigned a=0x60033d50;a<=0x60033d98;a+=4){char h[60];snprintf(h,sizeof(h),"REG %08x %08x\n",a,(unsigned)REG_READ(a));reply(h);}reply("END\n");
        }
        else if(!strcmp(line,"RFREG?")){char h[120];snprintf(h,sizeof(h),"RFREG %08x %08x %08x\n",(unsigned)REG_READ(0x60033d5c),(unsigned)REG_READ(0x60033d60),(unsigned)REG_READ(0x60033d64));reply(h);}
#endif
#ifdef S3_RF_PROBE
        else if(sscanf(line,"FREQEX %u %c",&n,&extra)==1 && n>=100 && n<=6000) {
            frequency_mhz=n;rx_ready=false;prepare_rx();reply("OK\n");
        }
#endif
        else if(!strcmp(line,"RANGE?")) {
            char answer[64];snprintf(answer,sizeof(answer),"RANGE %u %u 1\n",S3_FREQ_MIN,S3_FREQ_MAX);reply(answer);
        }
        else if(!strcmp(line,"INFO")) reply("S3SDR 6 burst 16380\n");
        else if(sscanf(line,"FREQ %u %c",&n,&extra)==1 && ((n>=S3_FREQ_MIN && n<=S3_FREQ_MAX))) {
            frequency_mhz=n;rx_ready=false;prepare_rx();reply("OK\n");
        } else if(((!strncmp(line,"CAP ",4) && sscanf(line,"CAP %u %u %c",&n,&rate,&extra)==2) ||
                   (!strncmp(line,"CAP20 ",6) && sscanf(line,"CAP20 %u %u %c",&n,&rate,&extra)==2)) &&
                   n>=256 && n<=IQ_WORDS && rate<=6) capture(n,rate,!strncmp(line,"CAP20 ",6)? (iq8?16:20):0);
        else reply("ERR command\n");
}

#ifdef ESP_SDR_T_EMBED_APPS
void t_embed_sdr_run(void) {
#else
void app_main(void) {
#endif
    esp_log_level_set("*",ESP_LOG_NONE);
    ESP_ERROR_CHECK(nvs_flash_init());
    usb_serial_jtag_driver_config_t usb={.tx_buffer_size=8192,.rx_buffer_size=8192};
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t cfg=WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
    ESP_ERROR_CHECK(esp_wifi_set_channel(1,WIFI_SECOND_CHAN_NONE));
    prepare_rx();
    esp_log_level_set("*",ESP_LOG_NONE);
    /* USB may be unplugged when the host uses the UART bridge. */
    (void)usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
    ESP_ERROR_CHECK(usb_serial_jtag_driver_uninstall());
    burst_serial_init();
    ring_capture_init();
#ifdef ESP_SDR_T_EMBED_APPS
    /* HUNT flags reach the card through this hook; the RAM ring is only a
     * convenience for the screen. */
    t_embed_ui_set_event_hook(t_embed_sdlog_event_hook);
    reply_scratch = (char *)heap_caps_malloc(REPLY_SCRATCH_CAP, MALLOC_CAP_SPIRAM);
    if (!reply_scratch)
        reply_scratch = (char *)heap_caps_malloc(REPLY_SCRATCH_CAP, MALLOC_CAP_8BIT);
    /* The app silences all logs; card and sniffer diagnostics are worth their
     * bytes on the wire when a bench is diagnosing a dead slot. */
    esp_log_level_set("sdlog", ESP_LOG_INFO);
    esp_log_level_set("wifisniff", ESP_LOG_INFO);
    esp_log_level_set("fatfs", ESP_LOG_INFO);
    esp_log_level_set("sdspi", ESP_LOG_INFO);
    esp_log_level_set("sdmmc", ESP_LOG_INFO);
#endif
#if CONFIG_ESP_SDR_T_EMBED_UI
#ifdef ESP_SDR_T_EMBED_APPS
    bool ui_ready = true;
#else
    bool ui_ready = t_embed_ui_init(frequency_mhz);
#endif
#endif
    char line[128];
    int owner=-1;
    int64_t lease_deadline=0;
    for(;;) {
        bool sniffing = false;
#ifdef ESP_SDR_T_EMBED_APPS
        t_embed_wifisniff_service();
        if (ui_ready && t_embed_ui_home_requested()) esp_restart();
        /* One radio, one owner at a time: with the 802.11 sniffer active the
         * raw dump path corrupts the MAC's RX state (proven by a StoreProhibited
         * panic in the Wi-Fi driver when both ran), so the capture windows stop
         * while frames are being collected and resume when it stops. The
         * console, knob and screen keep running — skipping the whole loop made
         * the sniffer unqueryable and unstoppable from the wire. */
        sniffing = t_embed_wifisniff_active();
#endif
        if(esp_timer_get_time()>=lease_deadline)owner=-1;
#if CONFIG_ESP_SDR_T_EMBED_UI
        if (ui_ready) {
            unsigned before_control_frequency = frequency_mhz;
            bool changed = t_embed_ui_poll_controls(&frequency_mhz);
            /* The sniffer owns the radio: a knob turn may still switch views,
             * but it must not retune or reset the PHY underneath the sniffer. */
            if (sniffing) frequency_mhz = before_control_frequency;
            if (frequency_mhz != before_control_frequency) {
                rx_ready = false;
                prepare_rx();
            }
            t_embed_ui_view_t view = {
                .frequency_mhz = frequency_mhz,
                .rate_code = t_embed_ui_rate_code(),
                .step_mhz = 1,
                .paused = t_embed_ui_paused(),
                .usb_transport = burst_serial_port() == BURST_SERIAL_USB,
            };
            /* The helper owns the selected tuning step; querying its stats
             * avoids keeping duplicate button state in the RF backend. */
            t_embed_ui_stats_t ui_state;
            t_embed_ui_get_stats(&ui_state);
            view.step_mhz = ui_state.step_mhz;
            if (changed || frequency_mhz != before_control_frequency)
                t_embed_ui_render_view(&view);
            else
                t_embed_ui_render_view(&view); /* also reflects host FREQ/USB commands */
        }
#endif
        int status=burst_serial_poll_line(line,sizeof(line));
        if(!status) {
#if CONFIG_ESP_SDR_T_EMBED_UI
            if (ui_ready && !sniffing && t_embed_ui_capture_due(esp_timer_get_time())) {
                unsigned rate = t_embed_ui_rate_code();
                unsigned nfft = 1024u;
                uint32_t prior_seq = 0, new_seq = 0;
                unsigned new_n = 0;
                (void)ring_capture_latest_spectrum(NULL, NULL, &prior_seq);
                ring_config_t local = {
                    .mode = RING_MODE_SPEC,
                    .rate = rate,
                    .duration_ms = 85,
                    .stride = 3,
                    .units_per_frame = 2,
                    .max_hold = false,
                    .stats = false,
                    .nfft = nfft,
                    .local_output = true,
                };
                ring_result_t result;
                prepare_rx();
                rx_filter_apply();
                ring_capture_run(&local, &result);
                rx_filter_restore();
                t_embed_ui_note_capture(&result, nfft, frequency_mhz, rate);
                const uint8_t *new_bins = NULL;
                if (ring_capture_latest_spectrum(&new_bins, &new_n, &new_seq) &&
                    new_seq != prior_seq && new_n == nfft) {
                    t_embed_ui_render_spectrum(new_bins, new_n);
#ifdef ESP_SDR_T_EMBED_APPS
                    t_embed_sdlog_note_frame(new_bins, new_n, frequency_mhz,
                                             ring_capture_rate_hz(rate),
                                             t_embed_gain_arg());
#endif
                }
                continue;
            }
#endif
            vTaskDelay(sniffing ? pdMS_TO_TICKS(10) : 1);
            continue;
        }
        int port=burst_serial_port();
        if(owner>=0 && owner!=port){reply("ERR busy\n");continue;}
        if(status<0){reply("ERR command_length\n");continue;}
        owner=port;
        if(!strcmp(line,"RELEASE")) {
            reply("OK\n");owner=-1;
        } else {
            handle_command(line);
        }
        /* Ownership covers the entire binary transaction. Silence releases it
         * after five seconds. */
        lease_deadline=esp_timer_get_time()+5000000;
    }
}
