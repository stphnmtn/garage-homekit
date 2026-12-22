# garage-homekit

Native HomeKit firmware for a Shelly Pro 1 on Ethernet (`garage.local`): garage door opener +
"Chargeur Voiture" switch, no hub software in the path. It replaced an ESPHome config; pins and
behaviour are mapped 1:1 in `main/board.h`. The first install went over ESPHome's own OTA, which
accepts any image.

## Behaviour

- Door: the Shelly only presses the key fob of a shared, self-closing door. Every "open" (HomeKit
  or the button) pulses GPIO2 for 500 ms, even when the door already shows open, so a press the
  door ignored can be re-sent; only a HomeKit "open" within 3 s of a press is dropped (the hub
  sometimes sends one tap twice). The state then goes opening (15 s), open, and is modelled closing
  on its own 32 s later (15 s). "Close" never pulses; it only moves the model. The state is a
  guess: an obstructed door is not detected. In the Home app, tapping an open door shows
  "closing"; tapping again sends a new "open".
  No position sensor: the state is a model.
- Front button: short press = door, double press = charger, 4–8 s = restart,
  10–15 s = erase HomeKit pairings (re-pair needed).
- Charger relay state survives reboots; switched off above 80 °C (internal NTC).
- LEDs: red = no network, blue = network up, green = door pulse.

## Security

- HomeKit (HAP over IP) from Espressif's esp-homekit-sdk, vendored at a pinned commit
  (`components/VENDORED`); our code is `main/` only.
- Updates: the device pulls releases itself (see below); `POST :8032/ota` remains for a local
  push. Either way ESP-IDF refuses any image not signed with our ECDSA key (public key in
  `keys/`), and the firmware refuses older versions. A new image is kept only once a HomeKit controller has connected through it
  (immediately if nothing is paired); otherwise the bootloader reverts to the previous one,
  after 5 min or at the next reset.
- Bootloader: the Shelly kept the one from its first serial flash, which ignores rollback
  (v2 and v3 never logged "image confirmed"). From v4 each image carries this build's
  bootloader and writes it over the old one once, after the first HomeKit connection. The
  ESP32 has no backup bootloader: power lost during that write (under a second) needs a cable.
- Setup code: never in an image. A local build carries the SRP salt and verifier
  (`tools/setup_info.py`, from Keychain `garage-homekit-setup`, `code/ID`) and the firmware
  stores them once in NVS (`main/setup.c`); builds without them, as in CI, use what the device
  holds. The verifier allows an offline search of the 10^8 codes, so it is kept as secret as
  the code.
- No Wi-Fi, no Bluetooth, no web UI.

## Use

    tools/keygen.sh                   one time: signing key + setup code into the Keychain
    tools/build.sh                    build + sign -> build/garage-homekit-signed.bin
    tools/qemu-test.sh                emulator tests: boot, OTA accept/refuse, rollback, bootloader
                                      replacement, pairing from NVS setup info, pulled updates (no secrets)
    tools/ota-push.sh                 local push, when GitHub is not an option

Losing the signing key means the next update needs a serial cable; keep a copy off the Mac.
`tools/build.sh` and `tools/sign.py` refuse a key that does not match `keys/ota_verify.bin`.

## CI, releases, updates

- `ci.yml` (push, pull request, manual): device build, then the emulator suite in the
  `espressif/idf` image named in `IDF_VERSION`, with a throwaway key and setup code.
- Release: bump `VERSION`, commit, push the tag `vN`. `release.yml` builds and tests, then
  waits for the owner's approval in the `release` environment (GitHub app or web), signs with
  the environment secret `OTA_SIGNING_KEY` (base64 PEM, the same key as the Keychain's) using
  `tools/sign.py` (openssl only), and publishes `version.txt` + `garage-homekit-signed.bin`.
- The device checks `releases/latest/download/version.txt` hourly. A newer version installs
  between 01:00 and 03:00 UTC (hour from the server's Date header; the device has no clock),
  only when the door is modelled closed and was not pressed for 10 min, and it reboots only
  under the same condition. The new image must then pass the HomeKit confirmation, or it is
  rolled back. Certificate expiry is not checked (no clock): the signature is what is trusted.
  Whether the charger relay drops during the reboot (a few seconds at most) is untested.
- Anyone who controls the GitHub account can sign: protect it with a passkey or 2FA.
- Espressif updates are applied by hand: bump `IDF_VERSION`, re-vendor `components/` from
  esp-homekit-sdk (record the commit in `components/VENDORED`, keep
  the local patch listed there), `idf.py update-dependencies`.

## Diagnostics

`curl http://garage.local:8032/status` and `curl http://garage.local:8032/log` (last 32 KB of
log lines, about a week; timestamps in ms since boot). Both live in RAM only: nothing is
logged to flash, and a reboot clears them. The only flash writes are the charger state on
change, HomeKit pairing changes, the setup info when a local build changes it, and the
one-time bootloader replacement.

- `/log` holds our own lines plus the HomeKit SDK's (tag `hap`), which it prints with `printf`:
  the linker routes `printf` into the log (`__wrap_printf` in `main/diag.c`). Logged: every
  write or pairing request with its body, every event sent, session and pairing messages,
  errors. Dropped: state reads, `GET /accessories`, response bodies (counted in `/status`).
- `/status` counters since boot: `hk_sessions` (open now: verified connections minus sessions
  the SDK freed), `hk_sessions_max`, `hk_connects`, `hk_controllers` (paired), `hap_writes`,
  `hap_reads`, `hap_idle_s` (seconds since the last request from a paired controller, -1 if
  none), `hap_db_gets` (`GET /accessories`, which an unauthenticated LAN probe also sends and
  gets a 470 for), `pulses`; then uptime, reset reason, heap, door model, charger,
  temperature, last update check.
- HomeKit sessions use TCP keepalive (`CONFIG_HAP_SESSION_KEEP_ALIVE_ENABLE`): a hub
  connection that died without closing is dropped, and logged, after about 5 min.
- Probing from the LAN: one connection at a time, closed by the client. The HomeKit server
  has 8 sockets and evicts the least recently used one, which can be the hub's.
