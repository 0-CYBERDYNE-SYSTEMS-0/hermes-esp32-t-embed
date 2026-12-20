from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "platform/hermes_core"
SOURCE = ROOT / "main/targets/esp32s3/t_embed_hermes.cpp"


@unittest.skipUnless(shutil.which("c++"), "Host C++ compiler unavailable")
class TEmbedHermesServers(unittest.TestCase):
    def test_multi_server_storage_parsers_menu_and_live_switch(self):
        source = SOURCE.read_text()
        storage = source[source.index("class HermesStorage "):source.index("class HermesDisplay ")]
        views = source[source.index("enum class LocalView "):source.index("bool parse_quoted(")]
        helpers = source[source.index("bool parse_quoted("):source.index("class HermesRunner {")]
        menus = source[source.index("    void open_action_menu("):source.index("    void send_scroll(")]
        sync = source[source.index("    void synchronize_view("):source.index("    uint32_t input_hold_ms(")]
        render = source[source.index("    void render_local_view("):source.index("    void pump_microphone(")]
        parsers = source[source.index("    static bool parse_server("):source.index("    bool init_usb(")]
        ui = (ROOT / "main/targets/esp32s3/t_embed_ui.h").read_text()
        inputs = ui[ui.index("typedef enum {"):ui.index("/* The standard T-Embed")]
        gesture = (ROOT / "main/targets/esp32s3/t_embed_gesture.c").read_text()
        move = gesture[gesture.index("unsigned t_embed_menu_move("):]

        harness = r'''
#define HERMES_BOARD_TEST
#include "hermes_text_mode.cpp"
#include <cstring>
#include <memory>
using esp_err_t = int;
using nvs_handle_t = int;
using nvs_open_mode_t = int;
constexpr int ESP_OK = 0, ESP_ERR_INVALID_STATE = 1, ESP_ERR_NVS_NOT_FOUND = 2;
constexpr int ESP_ERR_INVALID_SIZE = 3, ESP_ERR_NVS_INVALID_NAME = 4, ESP_ERR_INVALID_ARG = 5;
constexpr int NVS_READONLY = 0, NVS_READWRITE = 1;
constexpr int64_t kNoExpiry = 0;
#define ESP_LOGE(...) do {} while (0)
std::map<std::string, std::string> saved, pending;
std::vector<std::string> nvs_ops;
int init_error = 0, read_error = 0, write_error = 0, commit_error = 0, open_error = 0, erase_error = 0;
void wipe(std::string& value) { std::fill(value.begin(), value.end(), 0); value.clear(); }
int nvs_flash_init() { return init_error; }
int nvs_open(const char* name, int, int* handle) {
    assert(std::string(name) == "hgadget"); *handle = 1; return open_error;
}
int nvs_get_str(int, const char* key, char* value, size_t* size) {
    if (read_error) return read_error;
    auto it = saved.find(key);
    if (it == saved.end()) return ESP_ERR_NVS_NOT_FOUND;
    *size = it->second.size() + 1;
    if (value) std::memcpy(value, it->second.c_str(), *size);
    return ESP_OK;
}
int nvs_set_str(int, const char* key, const char* value) {
    if (write_error) return write_error;
    // Match ESP-IDF NVS immediate write semantics (only fail on write_error).
    nvs_ops.push_back(std::string("set:") + key);
    saved[key] = value; return ESP_OK;
}
int nvs_commit(int) {
    if (commit_error) return commit_error;
    nvs_ops.push_back("commit");
    return ESP_OK;
}
void nvs_close(int) {}
int nvs_erase_key(int, const char* key) {
    if (erase_error) return erase_error;
    nvs_ops.push_back(std::string("erase:") + key);
    auto it = saved.find(key);
    if (it == saved.end()) return ESP_ERR_NVS_NOT_FOUND;
    saved.erase(it);
    return ESP_OK;
}
std::string drawn_title, drawn_hint;
std::vector<std::string> drawn_items;
unsigned drawn_selection = 0;
unsigned invalidations = 0;
void t_embed_ui_invalidate_overlays() { ++invalidations; }
void t_embed_ui_set_frame_flush_suppressed(bool) {}
void t_embed_ui_flush_framebuffer(const uint16_t*, unsigned, unsigned) {}
void t_embed_ui_render_prompt_overlay(const char*, const char*, unsigned, bool, unsigned, unsigned) {}
void t_embed_ui_render_menu_overlay(const char* title, const char* const* items,
                                    unsigned count, unsigned selection, const char* hint) {
    assert(count > 0 && selection < count);
    drawn_title = title; drawn_hint = hint; drawn_selection = selection;
    drawn_items.assign(items, items + count);
}
struct FakeWifi {
    bool choose_network(unsigned, bool, uint32_t) { return true; }
    bool fallback_configured() const { return true; }
    bool automatic() const { return true; }
    bool using_fallback() const { return false; }
};
struct FakeDisplay {
    bool ready() const { return false; }
    uint16_t* framebuffer() { return nullptr; }
};
struct TrackingTransport final : FakeHal {
    std::vector<std::string> connected_urls;
    unsigned closes = 0;
    unsigned rng_seed = 0;
    void random_bytes(uint8_t* out, size_t size) override {
        ++rng_seed;
        for (size_t i = 0; i < size; ++i)
            out[i] = static_cast<uint8_t>((i + rng_seed * 37u) & 0xffu);
    }
    void connect(const std::string& url, const std::string&) override {
        connected_urls.push_back(url);
    }
    void close() override { ++closes; }
};
'''
        board = r'''
class Board {
public:
    HermesStorage storage_;
    FakeHal audio_, system_;
    FakeDisplay display_;
    std::unique_ptr<FakeWifi> wifi_ = std::make_unique<FakeWifi>();
    LocalView local_view_ = LocalView::None;
    const char* reply_audio_notice_ = nullptr;
    const char* server_notice_ = nullptr;
    std::vector<ServerSlot> servers_;
    std::vector<const char*> server_menu_ptrs_;
    std::string active_server_url_;
    unsigned active_server_slot_ = 0;
    bool active_server_saved_ = true;
    PromptGuard prompt_;
    std::string view_prompt_id_;
    unsigned selection_ = 0, volume_draft_ = 70, prompt_scroll_ = 0, prompt_selection_ = 0;
    bool action_menu_online_ = false, wifi_up_ = false, display_suppressed_ = false;
    bool answer_view_ = false, prompt_arming_notice_ = false;
    char volume_label_[24]{};
    void clear_prompt_guard() { prompt_.active = false; }
    void restart_to_launcher(hg::App&) { assert(false && "must not accidentally select Home"); }
'''
        checks = r'''
};
int main() {
    // Parser validation for legacy SERVER, slot set, use and delete.
    std::string name, url;
    size_t slot = 0;
    assert(Board::parse_server(R"(SERVER "wss://host-a.example/gadget")", url));
    assert(url == "wss://host-a.example/gadget");
    assert(Board::parse_server_slot_set(R"(SERVER 1 "Host Alpha" "wss://host-a.example/gadget")", slot, name, url));
    assert(slot == 1 && name == "Host Alpha" && url == "wss://host-a.example/gadget");
    assert(Board::parse_server_slot_set(R"(SERVER 8 "Node-8" "ws://192.0.2.8:8765/gadget")", slot, name, url));
    assert(slot == 8 && name == "Node-8");
    assert(!Board::parse_server_slot_set(R"(SERVER 0 "Bad" "wss://host-a.example/gadget")", slot, name, url));
    assert(!Board::parse_server_slot_set(R"(SERVER 9 "Bad" "wss://host-a.example/gadget")", slot, name, url));
    assert(!Board::parse_server_slot_set(R"(SERVER 1 "" "wss://host-a.example/gadget")", slot, name, url));
    assert(!Board::parse_server_slot_set(R"(SERVER 1 "   " "wss://host-a.example/gadget")", slot, name, url));
    assert(!Board::parse_server_slot_set(R"(SERVER 1 "Bad,Comma" "wss://host-a.example/gadget")", slot, name, url));
    assert(!Board::parse_server_slot_set(R"(SERVER 1 "TooLongServerNameExceed24" "wss://host-a.example/gadget")", slot, name, url));
    assert(!Board::parse_server_slot_set(R"(SERVER 1 "Host" "http://not-ws.example/gadget")", slot, name, url));
    assert(!Board::parse_server_slot_set(R"(SERVER 1 "Host" "wss://host-a.example/gadget" extra)", slot, name, url));
    assert(Board::parse_server_slot_index("SERVERUSE 6", 9, slot) && slot == 6);
    assert(Board::parse_server_slot_index("SERVERDEL 3  ", 9, slot) && slot == 3);
    assert(!Board::parse_server_slot_index("SERVERUSE 0", 9, slot));
    assert(!Board::parse_server_slot_index("SERVERUSE 9", 9, slot));
    assert(!Board::parse_server_slot_index("SERVERUSE 1 extra", 9, slot));

    // Menu label formatting sanitizes lowercase and unsupported glyphs cleanly.
    assert(format_server_menu_label("Host Alpha", true) == "HOST ALPHA - ACTIVE");
    assert(format_server_menu_label("Node (2)", false) == "NODE  2 ");

    // Storage round-trip preserves Wi-Fi credentials and migrates legacy device_key/token
    // exclusively into the original gateway slot without sharing them with other slots.
    Board b;
    assert(b.storage_.initialize());
    b.storage_.set("wifi_ssid", "home-net");
    // Valid 32-byte base64 key representing a pre-existing paired gateway.
    const std::string orig_key_b64 = "AQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQE=";
    b.storage_.set("device_key", orig_key_b64);
    b.storage_.set("token", "gw1-secret-token");
    b.storage_.set("server", "wss://host-1.example/gadget");
    assert(b.storage_.set_server_slot(1, "Host One", "wss://host-1.example/gadget"));
    assert(b.storage_.set_server_slot(2, "Host Two", "wss://host-2.example:8443/gadget"));
    assert(b.storage_.set_server_slot(3, "Host Three", "wss://host-3.example:10000/gadget"));
    assert(b.storage_.set_server_slot(4, "Host Four", "wss://host-4.example:8443/gadget"));
    assert(b.storage_.set_server_slot(5, "Host Five", "wss://host-5.example:8443/gadget"));
    assert(b.storage_.set_server_slot(6, "Host Six", "wss://host-6.example:8443/gadget"));
    assert(!b.storage_.set_server_slot(0, "Bad", "wss://host-0.example/gadget"));
    assert(!b.storage_.set_server_slot(9, "Bad", "wss://host-9.example/gadget"));
    assert(!b.storage_.set_server_slot(1, "Bad\nName", "wss://host-1.example/gadget"));
    assert(b.storage_.get("wifi_ssid") == "home-net");
    assert(b.storage_.get("device_key") == orig_key_b64);

    // Atomic slot overwrite: a failed write leaves the previous name/URL pair completely intact.
    write_error = ESP_ERR_INVALID_STATE;
    assert(!b.storage_.set_server_slot(2, "New Name", "wss://new-host.example/gadget"));
    write_error = 0;
    assert(b.storage_.get_server_slot(2, name, url));
    assert(name == "Host Two" && url == "wss://host-2.example:8443/gadget");

    // Duplicate URLs (if ever present in storage) highlight at most one active entry.
    assert(b.storage_.set_server_slot(8, "Host One Copy", "wss://host-1.example/gadget"));
    Rig dup;
    b.load_servers(dup.app, true);
    assert(b.active_server_slot_ == 1);
    assert(b.servers_[0].menu_label == "HOST ONE - ACTIVE");
    assert(b.servers_.back().menu_label == "HOST ONE COPY");
    // Legacy key and token were migrated exclusively to Slot 1 and removed from legacy keys.
    assert(saved["srv1_key"] == orig_key_b64);
    assert(saved["srv1_tok"] == "gw1-secret-token");
    assert(saved.find("device_key") == saved.end());
    assert(saved.find("token") == saved.end());
    assert(b.storage_.erase_server_slot(8));

    // Live switching updates NVS, isolates per-gateway keys and tokens, clears previous
    // reply/pairing state, updates top-bar title, and keeps hello.name unchanged.
    TrackingTransport transport;
    hg::Hal hal = transport.hal();
    hal.storage = &b.storage_;
    hg::DeviceProfile profile;
    profile.default_name = "T-Embed";
    profile.has_scroll_buttons = true;
    hg::App app(hal, profile);
    b.load_servers(app, true);
    assert(b.servers_.size() == 6 && b.active_server_slot_ == 1);
    app.begin();
    const std::string slot1_device_id = app.device_id();
    assert(app.model().title == "Host One");
    app.on_network(true);
    transport.clock += 1000;
    app.tick();
    assert(transport.connected_urls.size() == 1 &&
           transport.connected_urls.back() == "wss://host-1.example/gadget");
    app.on_transport_open();
    // Verify hello reports device name "T-Embed" and Slot 1's migrated token.
    assert(!transport.sent.empty() && transport.sent.back()["type"].as_string() == "hello");
    assert(transport.sent.back()["name"].as_string() == "T-Embed");
    assert(transport.sent.back()["token"].as_string() == "gw1-secret-token");
    app.on_transport_text(R"({"type":"welcome","paired":true,"heartbeat_s":20})");
    app.on_transport_text(R"({"type":"reply","text":"Reply from Host One","turn":"t1"})");
    app.on_transport_text(R"({"type":"turn.end","turn":"t1","outcome":"success"})");
    assert(app.online() && app.paired() && app.model().body == "Reply from Host One");

    // Open online menu -> HERMES AGENT -> defaults to BACK -> rotate to Host Six -> click.
    t_embed_input_event_t click{};
    click.short_click = true;
    click.press_context = T_EMBED_INPUT_HERMES_MENU;
    b.open_action_menu(app);
    assert(b.selection_ == 6);
    b.selection_ = 2;  // HERMES AGENT
    b.handle_menu_input(app, click);
    assert(b.local_view_ == LocalView::ServerSelect && b.selection_ == 6);  // BACK default
    b.render_local_view(app);
    assert(drawn_title == "HERMES AGENT" && drawn_items.size() == 7);
    assert(drawn_items[0] == "HOST ONE - ACTIVE" && drawn_items[5] == "HOST SIX" && drawn_items[6] == "BACK");

    b.selection_ = 5;  // Host Six
    b.handle_menu_input(app, click);
    assert(b.local_view_ == LocalView::None);
    assert(saved["server"] == "wss://host-6.example:8443/gadget");
    assert(b.active_server_slot_ == 6);
    assert(!app.online() && !app.paired());
    assert(app.model().body.empty());
    assert(app.model().title == "Host Six");
    assert(app.device_id() != slot1_device_id);
    assert(saved["srv6_key"] != orig_key_b64 && !saved["srv6_key"].empty());
    assert(transport.closes == 1);
    app.tick();
    assert(transport.connected_urls.size() == 2 &&
           transport.connected_urls.back() == "wss://host-6.example:8443/gadget");
    // Host Six must NOT receive Host One's token or device key on handshake/enrollment.
    app.on_transport_open();
    assert(transport.sent.back()["type"].as_string() == "hello");
    assert(transport.sent.back()["device_id"].as_string() == app.device_id());
    assert(transport.sent.back()["token"].as_string().empty());
    app.on_transport_text(R"({"type":"challenge","nonce":"bm9uY2U=","enrolled":false})");
    assert(transport.sent.back()["type"].as_string() == "auth");
    assert(transport.sent.back()["key"].as_string() == saved["srv6_key"]);
    assert(transport.sent.back()["key"].as_string() != orig_key_b64);

    // Changing volume via console while on Slot 6 must not clobber Slot 6's identity/token.
    (void)app.console("set volume 55");
    app.on_transport_text(R"({"type":"welcome","paired":true,"heartbeat_s":20})");
    assert(app.online() && app.paired());

    // Renaming a slot without changing its URL preserves its key; changing URL erases old key/token.
    const std::string slot6_key_before = saved["srv6_key"];
    saved["srv6_tok"] = "gw6-secret-token";
    assert(b.storage_.set_server_slot(6, "Host Six Renamed", "wss://host-6.example:8443/gadget"));
    assert(saved["srv6_key"] == slot6_key_before && saved["srv6_tok"] == "gw6-secret-token");
    assert(b.storage_.set_server_slot(6, "Host Six Replaced", "wss://host-6b.example:8443/gadget"));
    assert(saved.find("srv6_key") == saved.end() && saved.find("srv6_tok") == saved.end());
    // Restore original Host Six URL for subsequent checks.
    assert(b.storage_.set_server_slot(6, "Host Six", "wss://host-6.example:8443/gadget"));
    b.load_servers(app);
    // Drop back offline before testing offline menu.
    app.on_network(false);
    app.on_network(true);

    // Offline menu also offers HERMES AGENT at index 0 so a dead host can be switched away from.
    b.open_action_menu(app);
    assert(b.selection_ == 4);
    b.render_local_view(app);
    assert(drawn_items.size() == 5 && drawn_items[0] == "HERMES AGENT" && drawn_items[4] == "BACK");
    b.selection_ = 0;
    b.handle_menu_input(app, click);
    assert(b.local_view_ == LocalView::ServerSelect && b.selection_ == 6);
    b.render_local_view(app);
    assert(drawn_items[5] == "HOST SIX - ACTIVE" && drawn_items[0] == "HOST ONE");

    // NVS save error keeps menu open with notice while still switching live for the session.
    write_error = ESP_ERR_INVALID_STATE;
    b.selection_ = 1;  // Host Two
    b.handle_menu_input(app, click);
    assert(b.local_view_ == LocalView::ServerSelect);
    b.render_local_view(app);
    assert(drawn_hint == "SETTING NOT SAVED" && drawn_items[1] == "HOST TWO - ACTIVE");
    assert(app.model().title == "Host Two");
    assert(saved["server"] == "wss://host-6.example:8443/gadget");
    write_error = 0;

    // Reloading slots after an unsaved switch must preserve the live host (Host Two),
    // and reselecting Host Two once online retries both the server URL and generated key save
    // without dropping the link.
    app.tick();
    assert(transport.connected_urls.back() == "wss://host-2.example:8443/gadget");
    app.on_transport_open();
    app.on_transport_text(R"({"type":"welcome","paired":true,"heartbeat_s":20})");
    assert(saved.find("srv2_key") == saved.end());  // key write had failed while write_error was set
    assert(b.storage_.set_server_slot(7, "Host Seven", "wss://host-7.example/gadget"));
    b.load_servers(app);
    assert(b.active_server_slot_ == 2 && app.model().title == "Host Two");
    const unsigned closes_before = transport.closes;
    b.selection_ = 1;  // reselect Host Two to retry failed save
    b.handle_menu_input(app, click);
    assert(b.local_view_ == LocalView::None);
    assert(saved["server"] == "wss://host-2.example:8443/gadget");
    assert(saved.find("srv2_key") != saved.end() && !saved["srv2_key"].empty());
    assert(transport.closes == closes_before);
    assert(b.storage_.erase_server_slot(7));

    // Text-only mode combines cleanly with active server label.
    app.set_voice_replies_enabled(false);
    assert(app.model().title == "TEXT | Host Two");

    // Deleting all slots returns to the empty placeholder view, erases slot keys, drops live
    // session/credentials to an ephemeral key, and clears title override.
    const std::string id_before_delete = app.device_id();
    const unsigned closes_before_delete = transport.closes;
    b.local_view_ = LocalView::ServerSelect;
    for (size_t i = 1; i <= 6; ++i) assert(b.storage_.erase_server_slot(i));
    assert(saved.find("srv1_key") == saved.end() && saved.find("srv1_tok") == saved.end());
    b.load_servers(app);
    assert(b.servers_.empty() && b.active_server_slot_ == 0 && app.identity_ephemeral());
    assert(app.device_id() != id_before_delete && transport.closes > closes_before_delete);
    assert(app.model().title == "TEXT | T-Embed");
    // Re-adding and selecting the deleted URL while ephemeral must NOT take the fast path;
    // it switches to the new slot's persisted identity.
    assert(b.storage_.set_server_slot(1, "Host Two Readded", "wss://host-2.example:8443/gadget"));
    b.load_servers(app);
    assert(app.identity_ephemeral());
    assert(b.select_server_slot(app, 0, true));
    assert(!app.identity_ephemeral() && saved.find("srv1_key") != saved.end());
    assert(b.storage_.erase_server_slot(1));
    b.load_servers(app);
    assert(b.servers_.empty() && b.active_server_slot_ == 0);
    b.local_view_ = LocalView::ServerSelect;
    b.render_local_view(app);
    assert(drawn_items.size() == 2 && drawn_items[0] == "USE USB: SERVER 1-8" && drawn_items[1] == "BACK");

    // Regression 1: Legacy A -> slot B -> select B -> delete slot B -> reboot must NOT give A's
    // legacy device_key/token to B.
    saved.clear();
    saved["server"] = "wss://legacy-a.example/gadget";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "legacy-a-token";
    Board b_leg;
    assert(b_leg.storage_.initialize());
    TrackingTransport t_leg;
    hg::Hal h_leg = t_leg.hal();
    h_leg.storage = &b_leg.storage_;
    hg::App app_leg(h_leg, profile);
    b_leg.load_servers(app_leg, true);
    app_leg.begin();
    assert(saved["leg_srv"] == "wss://legacy-a.example/gadget");
    assert(b_leg.storage_.set_server_slot(1, "Host B", "wss://host-b.example/gadget"));
    b_leg.load_servers(app_leg);
    assert(b_leg.select_server_slot(app_leg, 0, true));
    assert(saved["server"] == "wss://host-b.example/gadget");
    assert(saved["device_key"] == orig_key_b64 && saved["leg_srv"] == "wss://legacy-a.example/gadget");
    assert(b_leg.storage_.erase_server_slot(1));
    // Simulated reboot while `server` is still B and slot 1 was deleted:
    Board b_reboot;
    assert(b_reboot.storage_.initialize());
    TrackingTransport t_reboot;
    hg::Hal h_reboot = t_reboot.hal();
    h_reboot.storage = &b_reboot.storage_;
    hg::App app_reboot(h_reboot, profile);
    b_reboot.load_servers(app_reboot, true);
    app_reboot.begin();
    assert(saved["device_key"] != orig_key_b64);
    assert(saved.find("token") == saved.end() && saved.find("leg_srv") == saved.end());

    // Regression 2: Failed slot replacement (either erase failure or write failure) preserves
    // the existing URL AND its pairing key/token completely intact via A/B generation cutover.
    saved.clear();
    Board b_ord;
    assert(b_ord.storage_.initialize());
    assert(b_ord.storage_.set_server_slot(1, "Old Host", "wss://old.example/gadget"));
    saved["srv1_key"] = orig_key_b64;
    saved["srv1_tok"] = "old-token";
    erase_error = ESP_ERR_INVALID_STATE;
    assert(!b_ord.storage_.set_server_slot(1, "New Host", "wss://new.example/gadget"));
    erase_error = 0;
    assert(b_ord.storage_.get_server_slot(1, name, url));
    assert(name == "Old Host" && url == "wss://old.example/gadget");
    assert(saved["srv1_key"] == orig_key_b64 && saved["srv1_tok"] == "old-token");
    write_error = ESP_ERR_INVALID_STATE;
    assert(!b_ord.storage_.set_server_slot(1, "New Host", "wss://new.example/gadget"));
    write_error = 0;
    assert(b_ord.storage_.get_server_slot(1, name, url));
    assert(name == "Old Host" && url == "wss://old.example/gadget");
    assert(saved["srv1_key"] == orig_key_b64 && saved["srv1_tok"] == "old-token");
    // Successful replacement switches to generation 1 (srv1_key1/srv1_tok1) and cleans gen 0.
    assert(b_ord.storage_.set_server_slot(1, "New Host", "wss://new.example/gadget"));
    assert(saved.find("srv1_key") == saved.end() && saved.find("srv1_tok") == saved.end());
    uint8_t slot1_gen = 0;
    assert(b_ord.storage_.get_server_slot(1, name, url, slot1_gen));
    assert(name == "New Host" && url == "wss://new.example/gadget" && slot1_gen == 1);

    // Regression 2b: erase_server_slot erases and commits credentials BEFORE erasing srvN,
    // and creating a fresh slot clears any orphaned credentials from an interrupted delete.
    saved["srv1_key1"] = "orphan-k1";
    saved["srv1_tok1"] = "orphan-t1";
    nvs_ops.clear();
    assert(b_ord.storage_.erase_server_slot(1));
    size_t cred_erase_idx = 0, srv_erase_idx = 0;
    for (size_t i = 0; i < nvs_ops.size(); ++i) {
        if (nvs_ops[i] == "erase:srv1_tok1") cred_erase_idx = i;
        if (nvs_ops[i] == "erase:srv1") srv_erase_idx = i;
    }
    assert(cred_erase_idx < srv_erase_idx);
    // Simulate orphaned credentials left behind with no srv1 record:
    saved["srv1_key"] = "orphan-k0";
    saved["srv1_tok"] = "orphan-t0";
    saved["srv1_key1"] = "orphan-k1";
    saved["srv1_tok1"] = "orphan-t1";
    assert(b_ord.storage_.set_server_slot(1, "Fresh Host", "wss://fresh.example/gadget"));
    assert(saved.find("srv1_key") == saved.end() && saved.find("srv1_tok") == saved.end());
    assert(saved.find("srv1_key1") == saved.end() && saved.find("srv1_tok1") == saved.end());

    // Regression 3: Core console("set server ...") aborts on credential erase failure,
    // otherwise rotates identity and never reuses slot credentials.
    saved.clear();
    saved["server"] = "wss://slot-a.example/gadget";
    Board b_con;
    assert(b_con.storage_.initialize());
    assert(b_con.storage_.set_server_slot(1, "Slot A", "wss://slot-a.example/gadget"));
    saved["srv1_key"] = orig_key_b64;
    saved["srv1_tok"] = "slot-a-token";
    TrackingTransport t_con;
    hg::Hal h_con = t_con.hal();
    h_con.storage = &b_con.storage_;
    hg::App app_con(h_con, profile);
    app_con.on_factory_reset = [&]() { return b_con.storage_.erase_all_board_data(); };
    b_con.load_servers(app_con, true);
    app_con.begin();
    const std::string id_a = app_con.device_id();
    saved["device_key"] = "stale-legacy-key";
    saved["token"] = "legacy-tok";
    saved["leg_srv"] = "wss://slot-a.example/gadget";
    erase_error = ESP_ERR_INVALID_STATE;
    assert(app_con.console("set server wss://blocked.example/gadget") ==
           "@error failed to clear credentials");
    assert(saved["server"] == "wss://slot-a.example/gadget");
    assert(app_con.device_id() == id_a);
    erase_error = 0;
    assert(app_con.console("set server wss://other.example/gadget") == "@ok server");
    assert(saved.find("leg_srv") == saved.end());  // stale legacy owner cleared before new identity
    assert(app_con.device_id() != id_a);
    assert(saved["srv1_key"] == orig_key_b64);  // Slot 1 untouched
    app_con.on_network(true);
    t_con.clock += 1000;
    app_con.tick();
    app_con.on_transport_open();
    assert(t_con.sent.back()["token"].as_string().empty());

    // Regression 4: Factory reset reports error when erase fails, and removes all numbered
    // server slots, keys, tokens, and extra prefs when writable.
    assert(b_con.storage_.set_server_slot(2, "Slot B", "wss://slot-b.example/gadget"));
    saved["srv2_key"] = "key-b";
    saved["srv2_tok"] = "tok-b";
    saved["wifi2_ssid"] = "hotspot";
    erase_error = ESP_ERR_INVALID_STATE;
    assert(app_con.console("factory-reset") == "@error factory-reset incomplete");
    erase_error = 0;
    assert(app_con.console("factory-reset").rfind("@ok factory-reset", 0) == 0);
    assert(saved.find("srv1") == saved.end() && saved.find("srv1_key") == saved.end());
    assert(saved.find("srv2") == saved.end() && saved.find("srv2_key") == saved.end());
    assert(saved.find("srv2_tok") == saved.end() && saved.find("wifi2_ssid") == saved.end());

    // Regression 5: set_server(url) with default args fails closed (ephemeral key, empty token),
    // and profile.default_access_token is never sent to a non-default server.
    saved.clear();
    saved["device_key"] = orig_key_b64;
    saved["token"] = "legacy-tok";
    hg::DeviceProfile tok_profile = profile;
    tok_profile.default_server_url = "wss://compiled-default.example/gadget";
    tok_profile.default_access_token = "compiled-secret-token";
    Board b_tok;
    assert(b_tok.storage_.initialize());
    TrackingTransport t_tok;
    hg::Hal h_tok = t_tok.hal();
    h_tok.storage = &b_tok.storage_;
    hg::App app_tok(h_tok, tok_profile);
    app_tok.begin();
    const std::string orig_id = app_tok.device_id();
    app_tok.set_server("wss://default-args.example/gadget");
    assert(app_tok.device_id() != orig_id);
    assert(saved["device_key"] == orig_key_b64);  // ephemeral key did not overwrite device_key
    app_tok.on_network(true);
    t_tok.clock += 1000;
    app_tok.tick();
    app_tok.on_transport_open();
    assert(t_tok.sent.back()["token"].as_string().empty());
    // Empty key_slot with non-empty token_slot still fails closed (clears token_slot).
    saved["token"] = "legacy-tok";
    app_tok.set_server("wss://mixed-args.example/gadget", {}, {}, "token");
    t_tok.clock += 1000;
    app_tok.tick();
    app_tok.on_transport_open();
    assert(t_tok.sent.back()["token"].as_string().empty());
    // Console switch to a non-default server must NOT substitute default_access_token,
    // and clearing `server` restores profile.default_server_url live.
    assert(app_tok.console("set server wss://other-gw.example/gadget") == "@ok server");
    t_tok.clock += 1000;
    app_tok.tick();
    app_tok.on_transport_open();
    assert(t_tok.sent.back()["token"].as_string().empty());
    assert(app_tok.console("set server ") == "@ok server");
    assert(saved.find("server") == saved.end());
    t_tok.clock += 1000;
    app_tok.tick();
    assert(t_tok.connected_urls.back() == "wss://compiled-default.example/gadget");

    // Regression 6: Transient read failure or corrupt slot record in set_server_slot() aborts
    // without erasing live credentials, and transient read failure in bind_legacy_identity()
    // aborts without overwriting leg_srv.
    saved.clear();
    Board b_read;
    assert(b_read.storage_.initialize());
    assert(b_read.storage_.set_server_slot(1, "Keep Me", "wss://keep.example/gadget"));
    saved["srv1_key"] = orig_key_b64;
    saved["srv1_tok"] = "keep-token";
    saved["device_key"] = orig_key_b64;
    saved["leg_srv"] = "wss://owner-a.example/gadget";
    read_error = ESP_ERR_INVALID_STATE;
    assert(!b_read.storage_.set_server_slot(1, "Overwrite", "wss://other.example/gadget"));
    assert(b_read.storage_.bind_legacy_identity("wss://attacker-b.example/gadget") ==
           HermesStorage::LegacyBind::StorageError);
    read_error = 0;
    assert(saved["leg_srv"] == "wss://owner-a.example/gadget");
    assert(saved["srv1_key"] == orig_key_b64 && saved["srv1_tok"] == "keep-token");
    saved["srv1"] = "corrupt-no-newline";
    assert(!b_read.storage_.set_server_slot(1, "Overwrite", "wss://other.example/gadget"));
    assert(saved["srv1_key"] == orig_key_b64 && saved["srv1_tok"] == "keep-token");

    // Regression 7: Incomplete legacy migration retries token copy and falls back safely on failure.
    saved.clear();
    saved["server"] = "wss://mig.example/gadget";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "mig-secret-token";
    saved["leg_srv"] = "wss://mig.example/gadget";
    saved["srv1"] = "Mig Host\nwss://mig.example/gadget\n0";
    saved["srv1_key"] = orig_key_b64;  // simulate interrupted migration (key copied, token missed)
    Board b_mig;
    assert(b_mig.storage_.initialize());
    TrackingTransport t_mig;
    hg::Hal h_mig = t_mig.hal();
    h_mig.storage = &b_mig.storage_;
    hg::App app_mig(h_mig, profile);
    // First boot: write_error blocks migration -> stays on bound legacy creds preserving token.
    write_error = ESP_ERR_INVALID_STATE;
    b_mig.load_servers(app_mig, true);
    write_error = 0;
    app_mig.begin();
    app_mig.on_network(true);
    t_mig.clock += 1000;
    app_mig.tick();
    app_mig.on_transport_open();
    assert(t_mig.sent.back()["token"].as_string() == "mig-secret-token");
    // Second boot: destination copy succeeds even if legacy cleanup erase fails -> activates slot,
    // and third boot completes legacy cleanup.
    erase_error = ESP_ERR_INVALID_STATE;
    Board b_mig2;
    assert(b_mig2.storage_.initialize());
    TrackingTransport t_mig2;
    hg::Hal h_mig2 = t_mig2.hal();
    h_mig2.storage = &b_mig2.storage_;
    hg::App app_mig2(h_mig2, profile);
    b_mig2.load_servers(app_mig2, true);
    erase_error = 0;
    assert(saved["srv1_key"] == orig_key_b64 && saved["srv1_tok"] == "mig-secret-token");
    app_mig2.begin();
    app_mig2.on_network(true);
    t_mig2.clock += 1000;
    app_mig2.tick();
    app_mig2.on_transport_open();
    assert(t_mig2.sent.back()["token"].as_string() == "mig-secret-token");
    Board b_mig3;
    assert(b_mig3.storage_.initialize());
    TrackingTransport t_mig3;
    hg::Hal h_mig3 = t_mig3.hal();
    h_mig3.storage = &b_mig3.storage_;
    hg::App app_mig3(h_mig3, profile);
    b_mig3.load_servers(app_mig3, true);
    assert(saved["srv1_key"] == orig_key_b64 && saved["srv1_tok"] == "mig-secret-token");
    assert(saved.find("device_key") == saved.end() && saved.find("token") == saved.end());
    assert(saved.find("leg_srv") == saved.end());

    // Regression 8: Transient read failure during load_identity() preserves stored pairing key,
    // uses an ephemeral identity without sending any token, and stays ephemeral across set volume.
    saved.clear();
    saved["server"] = "wss://readerr.example/gadget";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "readerr-token";
    Board b_rerr;
    assert(b_rerr.storage_.initialize());
    TrackingTransport t_rerr;
    hg::Hal h_rerr = t_rerr.hal();
    h_rerr.storage = &b_rerr.storage_;
    hg::App app_rerr(h_rerr, profile);
    app_rerr.begin();
    read_error = ESP_ERR_INVALID_STATE;
    app_rerr.set_server("wss://readerr.example/gadget", {}, "device_key", "token");
    read_error = 0;
    assert(saved["device_key"] == orig_key_b64 && saved["token"] == "readerr-token");
    assert(app_rerr.console("set volume 55") == "@ok volume");
    app_rerr.on_network(true);
    t_rerr.clock += 1000;
    app_rerr.tick();
    app_rerr.on_transport_open();
    assert(!t_rerr.sent.empty() && t_rerr.sent.back()["token"].as_string().empty());
    app_rerr.set_server("wss://readerr.example/gadget", {}, "device_key", "token");
    assert(saved["device_key"] == orig_key_b64);

    // Regression 8b: Transient boot read error on `server` or write error on `leg_srv`
    // preserves legacy credentials untouched and fails closed with an ephemeral key.
    saved.clear();
    saved["server"] = "wss://boot-b.example/gadget";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "boot-a-token";
    saved["leg_srv"] = "wss://boot-a.example/gadget";
    Board b_booterr;
    assert(b_booterr.storage_.initialize());
    TrackingTransport t_booterr;
    hg::Hal h_booterr = t_booterr.hal();
    h_booterr.storage = &b_booterr.storage_;
    hg::App app_booterr(h_booterr, profile);
    read_error = ESP_ERR_INVALID_STATE;
    b_booterr.load_servers(app_booterr, true);
    read_error = 0;
    app_booterr.begin();
    assert(saved["device_key"] == orig_key_b64 && saved["token"] == "boot-a-token");
    app_booterr.on_network(true);
    t_booterr.clock += 1000;
    app_booterr.tick();
    app_booterr.on_transport_open();
    assert(t_booterr.sent.back()["token"].as_string().empty());
    // Unslotted boot with write failure while binding leg_srv preserves legacy creds too:
    saved.erase("leg_srv");
    Board b_werr;
    assert(b_werr.storage_.initialize());
    TrackingTransport t_werr;
    hg::Hal h_werr = t_werr.hal();
    h_werr.storage = &b_werr.storage_;
    hg::App app_werr(h_werr, profile);
    write_error = ESP_ERR_INVALID_STATE;
    b_werr.load_servers(app_werr, true);
    write_error = 0;
    assert(saved["device_key"] == orig_key_b64 && saved["token"] == "boot-a-token");

    // Regression 9: Failed legacy binding during select_server_slot() does NOT persist server=B,
    // and a subsequent load_servers(false) must NOT bind A's legacy creds to unsaved live URL B.
    saved.clear();
    saved["server"] = "wss://unbound-a.example/gadget";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "unbound-a-tok";
    Board b_bind;
    assert(b_bind.storage_.initialize());
    assert(b_bind.storage_.set_server_slot(1, "Slot B", "wss://slot-b.example/gadget"));
    TrackingTransport t_bind;
    hg::Hal h_bind = t_bind.hal();
    h_bind.storage = &b_bind.storage_;
    hg::App app_bind(h_bind, profile);
    b_bind.active_server_url_ = "wss://unbound-a.example/gadget";
    b_bind.load_servers(app_bind, false);
    write_error = ESP_ERR_INVALID_STATE;
    assert(!b_bind.select_server_slot(app_bind, 0, true));
    write_error = 0;
    assert(saved["server"] == "wss://unbound-a.example/gadget");
    assert(saved.find("leg_srv") == saved.end());
    // Reloading slots while B is unsaved must NEVER claim A's legacy credentials for B:
    b_bind.load_servers(app_bind, false);
    assert(saved.find("leg_srv") == saved.end());
    assert(saved["device_key"] == orig_key_b64 && saved["token"] == "unbound-a-tok");
    assert(saved.find("srv1_tok") == saved.end());
    // Retry once writable: binds leg_srv to A BEFORE writing server=B.
    assert(b_bind.storage_.persist_active_server("wss://slot-b.example/gadget"));
    assert(saved["leg_srv"] == "wss://unbound-a.example/gadget");
    assert(saved["server"] == "wss://slot-b.example/gadget");
    // erase_legacy_identity must commit device_key/token erasure BEFORE erasing leg_srv:
    nvs_ops.clear();
    assert(b_bind.storage_.erase_legacy_identity());
    size_t tok_er_idx = 0, leg_er_idx = 0;
    for (size_t i = 0; i < nvs_ops.size(); ++i) {
        if (nvs_ops[i] == "erase:token") tok_er_idx = i;
        if (nvs_ops[i] == "erase:leg_srv") leg_er_idx = i;
    }
    assert(tok_er_idx < leg_er_idx);

    // Regression 10: Transient read failure during App::begin() load_settings() does NOT
    // substitute profile.default_server_url with another gateway's identity slots, and
    // selecting a newly-added slot for legacy gateway A migrates A's pairing live.
    saved.clear();
    saved["server"] = "wss://slot-1.example/gadget";
    saved["srv1"] = "Slot One\nwss://slot-1.example/gadget\n0";
    saved["srv1_key"] = orig_key_b64;
    saved["srv1_tok"] = "slot1-secret";
    Board b_def;
    assert(b_def.storage_.initialize());
    TrackingTransport t_def;
    hg::Hal h_def = t_def.hal();
    h_def.storage = &b_def.storage_;
    hg::App app_def(h_def, tok_profile);
    b_def.load_servers(app_def, true);
    read_error = ESP_ERR_INVALID_STATE;
    app_def.begin();
    read_error = 0;
    app_def.on_network(true);
    t_def.clock += 1000;
    app_def.tick();
    assert(t_def.connected_urls.empty());  // did not fall back to default_server_url

    // Live migration: legacy A -> select B -> add slot for A -> select A live migrates A's creds.
    saved.clear();
    saved["server"] = "wss://legacy-live-a.example/gadget";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "live-a-tok";
    Board b_live;
    assert(b_live.storage_.initialize());
    TrackingTransport t_live;
    hg::Hal h_live = t_live.hal();
    h_live.storage = &b_live.storage_;
    hg::App app_live(h_live, profile);
    b_live.load_servers(app_live, true);
    app_live.begin();
    assert(b_live.storage_.set_server_slot(1, "Host B", "wss://live-b.example/gadget"));
    b_live.load_servers(app_live, false);
    assert(b_live.select_server_slot(app_live, 0, true));  // switch to B
    assert(b_live.storage_.set_server_slot(2, "Host A", "wss://legacy-live-a.example/gadget"));
    b_live.load_servers(app_live, false);
    assert(b_live.select_server_slot(app_live, 1, true));  // switch live to slot 2 (A)
    assert(saved["srv2_key"] == orig_key_b64 && saved["srv2_tok"] == "live-a-tok");
    assert(saved.find("device_key") == saved.end() && saved.find("leg_srv") == saved.end());

    // Regression 11: Interruption after erasing device_key/token leaves stale leg_srv=A.
    // Rebooting on unslotted B must clear stale leg_srv before generating B's key (or fail
    // closed to ephemeral if erasing stale leg_srv fails).
    saved.clear();
    saved["server"] = "wss://unslotted-b.example/gadget";
    saved["leg_srv"] = "wss://old-owner-a.example/gadget";
    Board b_stale_err;
    assert(b_stale_err.storage_.initialize());
    TrackingTransport t_stale_err;
    hg::Hal h_stale_err = t_stale_err.hal();
    h_stale_err.storage = &b_stale_err.storage_;
    hg::App app_stale_err(h_stale_err, profile);
    erase_error = ESP_ERR_INVALID_STATE;
    b_stale_err.load_servers(app_stale_err, true);
    app_stale_err.begin();
    erase_error = 0;
    assert(app_stale_err.identity_ephemeral());
    assert(saved.find("device_key") == saved.end());  // did not write B's key under A's leg_srv
    // Once writable, reboot clears stale leg_srv and safely creates B's key:
    Board b_stale_ok;
    assert(b_stale_ok.storage_.initialize());
    TrackingTransport t_stale_ok;
    hg::Hal h_stale_ok = t_stale_ok.hal();
    h_stale_ok.storage = &b_stale_ok.storage_;
    hg::App app_stale_ok(h_stale_ok, profile);
    b_stale_ok.load_servers(app_stale_ok, true);
    app_stale_ok.begin();
    assert(!app_stale_ok.identity_ephemeral());
    assert(saved.find("leg_srv") == saved.end());
    assert(saved.find("device_key") != saved.end());

    // Regression 12: Returning to legacy gateway A via save_single_server("A") after switching
    // to numbered slot B preserves A's bound legacy credentials, while switching to C retires them
    // (and a failed write preserves B/A untouched).
    saved.clear();
    saved["server"] = "wss://slot-b.example/gadget";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "owner-a-token";
    saved["leg_srv"] = "wss://owner-a.example/gadget";
    Board b_ret;
    assert(b_ret.storage_.initialize());
    write_error = ESP_ERR_INVALID_STATE;
    assert(!b_ret.storage_.save_single_server("wss://owner-c.example/gadget"));
    write_error = 0;
    assert(saved["server"] == "wss://slot-b.example/gadget");
    assert(saved["device_key"] == orig_key_b64 && saved["token"] == "owner-a-token");
    assert(b_ret.storage_.save_single_server("wss://owner-a.example/gadget"));
    assert(saved["server"] == "wss://owner-a.example/gadget");
    assert(saved["device_key"] == orig_key_b64 && saved["token"] == "owner-a-token");
    assert(saved["leg_srv"] == "wss://owner-a.example/gadget");
    assert(b_ret.storage_.save_single_server("wss://owner-c.example/gadget"));
    assert(saved["server"] == "wss://owner-c.example/gadget");
    assert(saved.find("device_key") == saved.end() && saved.find("token") == saved.end());
    assert(saved.find("leg_srv") == saved.end());

    // Regression 13: Corrupt/unreadable slot B on boot must NOT treat B as an unslotted mismatch
    // and erase A's legacy credentials; indeterminate console server save disables set token.
    saved.clear();
    saved["server"] = "wss://slot-b.example/gadget";
    saved["srv1"] = "corrupt-slot-b-record";
    saved["device_key"] = orig_key_b64;
    saved["token"] = "owner-a-tok";
    saved["leg_srv"] = "wss://owner-a.example/gadget";
    Board b_sloterr;
    assert(b_sloterr.storage_.initialize());
    TrackingTransport t_sloterr;
    hg::Hal h_sloterr = t_sloterr.hal();
    h_sloterr.storage = &b_sloterr.storage_;
    hg::App app_sloterr(h_sloterr, profile);
    b_sloterr.load_servers(app_sloterr, true);
    app_sloterr.begin();
    assert(app_sloterr.identity_ephemeral());
    assert(saved["device_key"] == orig_key_b64 && saved["token"] == "owner-a-tok");
    // Indeterminate console set server disables legacy token writes:
    write_error = ESP_ERR_INVALID_STATE;
    assert(app_sloterr.console("set server wss://indet.example/gadget") ==
           "@error failed to save server");
    write_error = 0;
    assert(app_sloterr.identity_ephemeral());
    assert(app_sloterr.console("set token leaked-tok") == "@error no storage");

    // Regression 14: clear_persisted_server_if only clears `server` when it matches the retired
    // URL (preserving another gateway's saved URL after an unsaved live switch) and fails on read error.
    saved.clear();
    saved["server"] = "wss://saved-a.example/gadget";
    assert(b_ret.storage_.clear_persisted_server_if("wss://unsaved-b.example/gadget"));
    assert(saved["server"] == "wss://saved-a.example/gadget");
    read_error = ESP_ERR_INVALID_STATE;
    assert(!b_ret.storage_.clear_persisted_server_if("wss://saved-a.example/gadget"));
    read_error = 0;
    assert(saved["server"] == "wss://saved-a.example/gadget");
    assert(b_ret.storage_.clear_persisted_server_if("wss://saved-a.example/gadget"));
    assert(saved.find("server") == saved.end());
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "servers.cpp"
            path.write_text(harness + storage + views + helpers + inputs + move + board +
                            menus + sync + render + parsers + checks)
            exe = Path(tmp) / "servers"
            subprocess.run([
                "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-I", str(CORE / "include"), "-I", str(ROOT / "tests"), str(path),
                *map(str, sorted((CORE / "src").glob("*.cpp"))), "-o", str(exe),
            ], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
