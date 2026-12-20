# T-Embed Hermes setup

This guide is for the standard T-Embed ESP32-S3R8 running the three-app launcher. The Hermes app uses the board's native USB Serial/JTAG connection for setup and diagnostics. This repository currently provides source-build instructions; it does not publish a firmware release image.

## Set up the Hermes Gadget gateway

Install and configure [Hermes Agent](https://github.com/NousResearch/hermes-agent) on each gateway computer first, including a working model provider and speech configuration. Then install the community Gadget platform plugin (from the curated plugin catalog or at the pinned revision below), enable it, restart the gateway, and ask it for the device URL:

```sh
hermes plugins install gadget --enable
# Or pinned to an explicit revision:
# hermes plugins install https://github.com/Adolanium/hermes-gadget-sdk.git#plugin --ref c3df35f82746d1f711ee1ee885d46552210dac2a --enable
hermes config set platforms.gadget.enabled true
hermes gateway restart
hermes gadget info
```

The default device URL is `ws://<gateway-LAN-address>:8765/gadget`. The port or path can be customized, and a gateway configured with TLS reports a `wss://` URL. Use the complete URL printed by `hermes gadget info`; the T-Embed must be able to reach that host and port over the LAN. Do not use `localhost` or `127.0.0.1` for a gateway running on another computer. Check that the firewall allows the configured port and that guest-network or VLAN isolation does not block the board.

## Provision Wi-Fi and connect the board

Connect the board by USB and find its serial port. On macOS:

```sh
ls /dev/cu.usbmodem*
screen /dev/cu.usbmodemXXXX 115200
```

Replace `XXXX` with the port shown on your Mac. At the launcher, rotate to **Hermes** and click the knob. Send one command per line; each line must end with Enter/newline. `HELP` prints the command list.

The serial console does not echo typed characters, so the line may look blank while you type. Press Enter and wait for the board's reply. This ESP32-S3 uses 2.4 GHz Wi-Fi; use a 2.4 GHz SSID and make sure the board and gateway can communicate on the same LAN.

Set Wi-Fi:

```text
WIFI "YOUR_SSID" "YOUR_WIFI_PASSWORD"
```

To retain that network and add a phone hotspot as a fallback, reopen Hermes and send:

```text
WIFI2 "YOUR_HOTSPOT_SSID" "YOUR_HOTSPOT_PASSWORD"
```

The primary and fallback credentials are stored separately. Hermes tries the primary
network when opened and alternates between the saved networks after failed connection
attempts, with increasing retry delays. It stays on a working network until disconnected;
it does not interrupt a working hotspot connection to search for home Wi-Fi. With no
fallback configured, it continues retrying the primary network. On an iPhone, enable
**Allow Others to Join** and **Maximize Compatibility** under Personal Hotspot.

To choose a network directly, click the knob and open **Wi-Fi Network**. Select
**Phone Hotspot**, **Home Wi-Fi**, or **Auto (Home First)**. Manual selection retries
only that network. The choice lasts until Hermes is reopened, when automatic
selection resumes; saved credentials are unchanged.

The board does not run a Tailscale client, and an iPhone hotspot does not give hotspot
clients the phone's Tailscale connection. Remote use needs a gateway address reachable
from the hotspot. Tailscale Funnel can provide a `wss://<computer>.<tailnet>.ts.net/gadget`
address usable on both networks; Funnel makes the endpoint publicly reachable. Verify
gateway authentication and device pairing before enabling it. Private Tailscale Serve
alone is accessible only from the tailnet.

For a gateway listening on local port 8765, enabling Funnel on the gateway computer
uses `tailscale funnel --bg http://127.0.0.1:8765`. Take the hostname printed by
Tailscale and set the board's server to `wss://<that-hostname>/gadget` (default HTTPS
port 443). Keep the gateway computer awake. This changes the gateway's exposure to
the public internet; confirm that is intended before running the Funnel command.

When connecting the T-Embed to multiple Hermes instances across a tailnet, Tailscale
Funnel toggles public exposure **per HTTPS port** (ports `443`, `8443`, and `10000`). If
a host already serves private tailnet-only services on port `443`, keep `443` private and
expose Hermes Gadget on a dedicated free Funnel port instead:

```sh
tailscale funnel --bg --https=8443 http://127.0.0.1:8765
# or --https=10000 if 8443 is already in use by tailnet-only Serve routes
```

Save each host's resulting `wss://<machine>.<tailnet>.ts.net:<port>/gadget` URL in a
numbered `SERVER <1-8>` slot with a short human-readable label. Because the Funnel URL
resolves over public DNS with TLS, every saved host works across both Home Wi-Fi (`WIFI`)
and Phone Hotspot fallback (`WIFI2`), independent of LAN DHCP addresses or host firewalls.
The active slot's label appears in the Hermes top title bar and **Hermes Agent** menu so
you can always tell which machine you are talking to. Each numbered slot stores its own
isolated device key and optional access token (`srv1_key`..`srv8_key`), so compromising or
enrolling a new gateway cannot expose credentials for any other gateway; approve
`hermes gadget pair` once per host. Saving your existing single-server URL into a slot
migrates its original pairing key into that slot automatically.

After the board restarts, select Hermes again and set the URL reported by `hermes gadget info`:

```text
SERVER "ws://YOUR_GATEWAY_LAN_ADDRESS:8765/gadget"
```

Replace the example with the exact URL printed by `hermes gadget info`; use its `wss://` scheme if TLS is configured. The firmware accepts lowercase `ws://` or `wss://` URLs with a nonempty host. It does not discover a gateway or choose a host, port, or WebSocket path for you.

To switch between multiple Hermes gateways from the device menu, save up to eight named gateways in NVS slots `1` through `8`:

```text
SERVER 1 "Desk Mac" "wss://desk.example.ts.net/gadget"
SERVER 2 "Lab Server" "wss://lab.example.ts.net:8443/gadget"
SERVERS
SERVERUSE 2
SERVERDEL 2
```

Saving or deleting a numbered slot updates NVS immediately without restarting. `SERVERUSE <1-8>` (or selecting an entry in the **Hermes Agent** menu) persists that gateway as the active server, loads that slot's isolated device key and token, clears the previous host's reply/pairing state, updates the top title bar with the slot name, and reconnects live without rebooting. Once paired with each gateway, switching reconnects straight to Ready; overwriting a slot with a different URL or deleting it erases that slot's key and token. `SERVERS` lists slot numbers and labels only; it never prints URLs.

Each successful `WIFI`, `WIFI2`, or single-URL `SERVER` command is saved to NVS and replies `OK ... SAVED; RESTARTING`. The board restarts to the launcher, briefly reconnecting USB; select Hermes again. Wi-Fi credentials and Hermes pairing data are retained in the `hgadget` namespace. If NVS is unavailable, setup reports an error and does not erase it automatically.

When the device displays a pairing code, approve it from the Hermes host:

```sh
hermes gadget pair
```

Confirm the device name and pairing code shown by the command. After approval, the device should return to Ready.

On the tested host, Hermes used local `faster-whisper` with the `base` model on CPU/int8. Its first voice request took longer while the model downloaded and loaded. With idle unloading disabled, later requests reuse the model while the gateway process remains running. Your speech provider and configuration may differ; model startup is separate from the audio clip's duration.

### Command format and limits

- `WIFI "ssid" "password"`: SSID is required and may be up to 32 bytes; password may be empty and may be up to 63 bytes.
- `WIFI2 "ssid" "password"`: saves the fallback network with the same limits, preserving the primary credentials.
- `SERVER "url"`: URL may be up to 255 bytes and must start with `ws://` or `wss://` followed by a host.
- `SERVER <1-8> "name" "url"`: saves a named gateway slot without restarting. Name is 1 to 24 printable ASCII bytes (no quotes, backslashes, or commas); URL follows the same rules as `SERVER`.
- `SERVERUSE <1-8>` / `SERVERDEL <1-8>` / `SERVERS`: select a saved gateway live, delete a slot, or list configured slot numbers and names (never URLs).
- Wi-Fi quoted values may contain a literal quote as `\"` and a literal backslash as `\\`. These are the only supported escapes. `SERVER` URLs additionally reject decoded quotes and backslashes. Other control characters are rejected. The complete input line is limited to 511 bytes.
- Values are entered directly into the serial terminal, not through a shell. Do not include real credentials in shell history, screenshots, logs, or shared examples.

If a command is malformed, the board replies with a syntax error and stays running. `ERR WIFI SAVE FAILED`, `ERR WIFI2 SAVE FAILED`, `ERR SERVER SAVE FAILED`, or `ERR NVS UNAVAILABLE` means the setting was not confirmed saved; use `STATUS`/`DIAG` to inspect reported state and errors.

Wi-Fi disconnections show the ESP-IDF reason number and signal strength on screen and as `WIFI_REASON`/`WIFI_RSSI` in `DIAG`. Reason 4 means an association timeout or an inactivity disconnect from the access point, 201 means no access point was found, 202 means authentication failed, and 204 means the handshake timed out. A successful IP connection clears the reason to zero. These diagnostics do not display credentials.

The T-Embed profile allocates eligible Wi-Fi/LwIP memory and mbedTLS allocations in PSRAM and retains four internal static TX buffers for DMA. TLS uses software AES to avoid hardware AES DMA allocation failures when internal memory is low. Ordinary allocations larger than 1024 bytes, including the WebSocket client's 4096-byte receive and transmit buffers, prefer PSRAM. A 32 KiB internal reserve supports task stacks and DMA; the SDK keeps allocations that require internal memory there.

## Status and diagnostics

Send these read-only commands from the Hermes app's serial console:

```text
STATUS
DIAG
```

`STATUS` reports whether primary Wi-Fi, fallback Wi-Fi, and a server URL are configured, the active Wi-Fi profile (`PRIMARY` or `FALLBACK`), selection mode (`AUTO` or `MANUAL`), the configured server slot count (`SERVERS`) and active slot number (`ACTIVE_SERVER`), Wi-Fi up/down, the Hermes screen state, pairing state, mic/speaker readiness, and NVS readiness. `DIAG` reports free/largest internal memory, free PSRAM, and NVS, Wi-Fi, mic, and speaker error names. Neither command prints the SSID, password, server URL, or pairing key. `SERVERS` lists configured slot numbers and labels only, never URLs. `HELP` lists all supported commands; there is no command for reading stored credentials.

## Speaker wiring

The Hermes speaker output is I2S for a MAX98357A amplifier: T-Embed GPIO7 is BCLK, GPIO5 is WS/LRCLK, and GPIO6 is DOUT to the amplifier's data input. Share ground and supply the amplifier according to its board/module specifications. Connect the speaker to the amplifier outputs; do not connect a passive speaker directly to an ESP32 GPIO.

## Knob controls

- In the launcher, rotate to Hermes and click to open it.
- In Hermes Ready or while viewing a reply, hold the knob for about 300 ms to start push-to-talk. Wait for **Listening**, speak, then release to send.
- While Thinking or Speaking, a hold cancels the active turn and begins a new recording. A short click opens the action menu.
- While Listening, turn the knob to cancel/discard the recording; the release is consumed and does not send it.
- In the action menu, rotate to select and click to activate. When Hermes is online and paired, it offers Cancel Turn, New Conversation, Hermes Agent, Reply Settings, Wi-Fi Network, Home, and Back (scrolling automatically when more than six items are shown). Back is the default selection. New Conversation requires a second confirmation, defaulting to No; Home is an explicit selection.
- Open **Hermes Agent** to switch between saved gateways (up to eight slots). The active gateway is marked `- ACTIVE` and shown in the top bar while connected; Back is the default selection. Switching reconnects live without rebooting.
- Open **Reply Settings** (formerly Reply Audio), then click **Voice replies: On/Off** to toggle spoken output. Off stops current playback while the answer continues as text. Microphone input still works. **TEXT** appears in the title bar, and the preference survives restart. Volume is a separate entry inside Reply Settings; changing it does not turn voice replies on. On allows subsequent audio streams, including a later segment of an answer already in progress; discarded audio is not replayed.
- Replies wrap to the landscape screen width. Turn counterclockwise to read earlier lines and clockwise for later lines. Incoming text preserves a manually selected position, and completed replies stay visible. This scrolls the current reply only; starting another recording or New Conversation clears it. There is no horizontal scrolling or saved reply history.
- For an approval prompt, rotate to read/scroll the prompt, then click to open the answer view. It defaults to Deny. Rotate to choose, then make a fresh click after the 600 ms arming window to send the correlated answer. A held press cannot approve a prompt, and approval never uses voice capture.
- While offline or pairing, recording is disabled. The menu offers Hermes Agent, Wi-Fi Network, Reply Settings, Home, and Back, so you can switch agents or select silence before connecting.

**Text size** in Reply Settings cycles Normal, Large, and X-Large on each click and stays in the menu so you can keep cycling. It scales reply, card, and status text only (52 columns by 13 rows at Normal, 26 by 6 at Large, 17 by 4 at X-Large); the title bar, header, and mascot screens keep their size. The choice is saved in NVS (`text_size`) and applies at boot. The column and row counts reported to the gateway reflect the size at connect time. A failed save shows **SETTING NOT SAVED**.

Voice replies default to On when no preference has been saved. If the preference cannot be read, Hermes selects Off and shows **VOICE SETTING ERROR** in Reply Settings. **SETTING NOT SAVED** means the requested mode is active for this session but may not survive restart. Local muting does not disable gateway TTS generation or reduce its network traffic. Quiet speech recognition still depends on the microphone and gateway transcription.

## Build and validation

From the repository root, source `export.sh` from an ESP-IDF checkout at the T-Embed profile's pinned revision (`25fe69f946311abdaf9ad56591f25fedbc20ac98`). The build helper checks that `IDF_PATH` points to this exact commit, then builds and exports the T-Embed profile:

```sh
git clone https://github.com/espressif/esp-idf.git ../esp-idf-hermes-t-embed
git -C ../esp-idf-hermes-t-embed checkout 25fe69f946311abdaf9ad56591f25fedbc20ac98
git -C ../esp-idf-hermes-t-embed submodule update --init --recursive
../esp-idf-hermes-t-embed/install.sh esp32s3
source ../esp-idf-hermes-t-embed/export.sh
python3 tools/build_firmware.py --profile t-embed --version local --output artifacts
```

The output profile directory (`artifacts/t-embed`) must not already exist; choose a fresh `--output` directory if needed. Inspect the generated combined map and image/partition sizes before flashing. To flash the just-built profile, substitute the T-Embed's serial port:

```sh
IDF_COMPONENT_MANAGER=1 python3 "$IDF_PATH/tools/idf.py" \
  -C "$PWD" -B "$PWD/build-t-embed" \
  -p /dev/cu.usbmodemXXXX flash
```

Hardware validation confirmed Wi-Fi connection, gateway pairing, and a fast voice conversation on the board. Prompt handling and repeated app transitions have not been comprehensively tested; a successful compile alone does not verify those behaviors.

## Spoken replies stop after about 10 seconds

If a long spoken answer plays for roughly 10 seconds and stops, while the text still arrives, the
cutoff is on the gateway: it gives its streaming-TTS synthesiser a fixed 10 s to finish once the
answer text is complete, then cancels the audio stream. The board's serial log shows it as
`rx audio.abort` shortly before `rx reply`. A slow local TTS model needs a longer wait. Stock gateways
hard-code 10 s; the gateway used while developing this firmware was patched to read
`tts.streaming.finalize_timeout_s`. See `docs/HERMES-INTERNAL-RAM-VALIDATION.md`.
