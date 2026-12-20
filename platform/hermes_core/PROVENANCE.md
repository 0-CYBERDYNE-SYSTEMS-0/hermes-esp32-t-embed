# Hermes portable core provenance

The files under `src/` and `include/hg/` are copied from the portable core at
`firmware/core/` in [Adolanium/hermes-gadget-sdk](https://github.com/Adolanium/hermes-gadget-sdk),
commit `edecb81c22f1c9308338735b0613be3d341e94ac`.

The imported source closure is `app.cpp`, `canvas.cpp`, `crypto.cpp`,
`font5x7.cpp`, `json.cpp`, `mascot_data.cpp`, `protocol.cpp`, `touch.cpp`,
`ui.cpp`, and `vad.cpp`, with the required headers from `include/hg/`. The
upstream MIT license is preserved in `LICENSE`; `mascot_data.cpp` also contains
Hermes Agent mascot artwork, whose attribution is preserved in `NOTICE`.

Local changes add a device-side voice-reply playback switch. Profiles with scroll
controls retain reply text and manual scroll positions instead of automatically
paging or hiding replies. Text still uses the upstream wrapping and renderer.

A device-side reading text size (`App::set_text_size`, `Ui::set_text_size`, 1-3x) scales body and
detail text only; the bars, header and hero screens keep their size. Default behaviour is unchanged.

Device-side live gateway switching (`App::set_server`, `App::set_identity_keys`,
`App::set_server_label`) loads isolated per-gateway device key and access token storage keys
(with empty/default `set_server` identity slots or `Storage::read_failed()` forcing an ephemeral
fail-closed key and no token without overwriting stored keys, and `profile_.default_access_token`
restricted to `profile_.default_server_url`), resets previous-host session/pairing state before
reconnecting, routes console `set server` and `get`/`set token` through the active identity slots,
invokes optional `App::on_factory_reset` during `factory-reset`, and optionally shows the active
host label in the top title bar without altering the device name sent in `hello`. Default
behaviour is unchanged when no label or alternate identity keys are set.
