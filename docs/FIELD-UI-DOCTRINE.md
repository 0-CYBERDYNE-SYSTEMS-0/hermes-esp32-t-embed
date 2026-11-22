# Field-UI doctrine on the T-Embed SDR app

Date: 2026-11-21
Scope: `main/targets/esp32s3/t_embed_ui.c`, `t_embed_scenes.*`, `receiver.c`
Status: implemented and host-tested; hardware pass outstanding.

The doctrine is a synthesis of instrument-practice rules both the intelligence community
and USACE argue for: **a display must never be confidently wrong, must name its own
freshness, must protect the bearer, and must not let a tap destroy a session.** It is not
a published joint standard, and nothing here is a redesign — the views, palette and knob
mapping are unchanged.

## What the operator now sees

| Demand | On the glass | Where |
|---|---|---|
| D1 whole truth | verdict, frequency, view name, state, age, page dots on every instrument view | `scene_chrome()` |
| D2 every number carries a clock | `LIVE 0.3S` / `PAUSED 4.1S` / `STALE 12.4S`, right-aligned in the header | `scene_chrome()`, `draw_status_bars()` |
| D3 stale is a state | red `NO FEED - LAST 12.4S - FROZEN` banner across the top of the body, animation clock frozen | `scene_chrome()` |
| D5 irreversible acts are held | `HOME` in the SDR menu opens a 1 s held confirm with a ten-block progress bar; a tap cancels | `t_embed_ui_render_confirm_overlay()`, `t_embed_ui_poll_controls()` |
| D8 machine parity | sequence-numbered operator log, last entry on the INFO view, full ring on `AUDIT?` | `ui_audit_push()`, `t_embed_ui_audit_text()` |

The state word and its age occupy the same field in every view, including the
scanline-rendered SPECTRUM view, so the instrument does not change vocabulary when the
view changes.

## Data flow

One heartbeat drives every age field: `last_data_ms`, stamped in
`t_embed_ui_render_spectrum()` the moment bins arrive. `data_age_ms()` clamps to 60 s and
falls back to boot time before the first frame, so a radio that never delivers still goes
`STALE` instead of showing `LIVE 0.0S` forever.

`link_state()` maps that to `SCENE_LINK_LIVE`, `SCENE_LINK_PAUSED` (operator paused) or
`SCENE_LINK_STALE` (older than `SCENE_STALE_MS`, 1500 ms). Scenes receive both the state
and the age in `scene_frame_t`, and the animation clock (`now_ms`) stops advancing while
stale — a sweeping radar on a dead feed is exactly the lie the doctrine forbids.

## Memory

| Allocation | Size | Where |
|---|---|---|
| `viz_fb` (existing) | 108,800 B | PSRAM |
| `ui_audit` ring, 24 entries | ~600 B | PSRAM, `MALLOC_CAP_SPIRAM` |

No new static buffers, no new tasks. `sram_guard.ld` is untouched. The audit ring is
allocated next to the framebuffer and a failed allocation is recorded as a failure rather
than silently dropped.

## Serial

`AUDIT?` returns the newest eight entries, one per line:

```
SEQ 0042 T1244 HOME ARM
SEQ 0041 T1241 MENU OPEN
```

Action names only. The ring can never hold a credential, so it is safe to print; it stays
inside the repo rule that diagnostics never emit SSID, password, server URL or pairing key.

## Deliberately not done in this pass

- **Hermes app chrome.** `HermesDisplay` in `t_embed_hermes.cpp` still draws its own
  header across the `hg::Display` boundary. Parity needs a small C entry point
  (`t_embed_ui_chrome_begin/end`) rather than a second copy of the drawing code.
- **MIC screen.** Same reason: it has its own renderer; the shared header has not been
  retrofitted yet.
- **Menu overlay chrome.** Menus still take the whole screen and replace the header; the
  state chip is not visible while a menu is open. This is the next invariant to fix.
- **Earcons and LED state vocabulary.** The LED still follows the verdict only.

## Verification

The panel itself, not a mockup: `SHOT?` streams the framebuffer the device last
wrote (big-endian RGB565, 320×170), and `tools/shot.py` turns it into a PNG.

```sh
python3 tools/shot.py --port /dev/cu.usbmodem1101 --out /tmp/panel.png
python3 tools/shot.py --port ... --command "APP SDR" --command "VIEW SPECTRUM" \
        --wait 12 --out /tmp/spectrum.png
```

`VIEW <name>` is the console twin of the knob's view cycle, so a host can put the
device on any screen before grabbing it. Captures live in `validation/field-ui/`.

Host:

```sh
python3.12 -m unittest discover -s tests            # 64 tests
python3.12 -m unittest discover -s host/rfkit -p 'test_*.py'
```

Hardware checklist (needs the board):

1. Boot to DIAL; header shows `LIVE 0.xS` counting.
2. Kill the feed (PAUSE, or unplug the source): within 1.5 s the header turns red, the
   banner appears, and the dial needle stops moving.
3. Resume: banner clears, age resets, `LIVE` returns.
4. Menu → `HOME` → confirm panel. A tap cancels; a 1 s hold restarts to the launcher.
5. SPECTRUM view: the same state field is present and ticks while idle.
6. INFO view: `SEQ nnnn <action>` matches the last thing you did.
7. `AUDIT?` over serial returns the same sequence, newest first.
