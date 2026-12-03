# levoit-matter

Matter firmware for Levoit Core air purifiers. It runs on the ESP32 already inside the purifier and talks to Apple Home directly. No cloud, no VeSync account, no hub.

## Models

All share [tuct/levoit](https://github.com/tuct/levoit)'s protocol core.

| Model      | Speeds  | Auto | Air quality | State    |
| ---------- | ------- | ---- | ----------- | -------- |
| Core 300S  | 3       | Yes  | Yes         | Works    |
| Core 200S  | 3       | No   | No          | Untested |
| Core 400S  | 4       | Yes  | Yes         | Untested |
| Core 600S  | 4       | Yes  | Yes         | Untested |
| Sprout     | 4       | Yes  | Yes         | Untested |
| EverestAir | 3+Turbo | Yes  | Yes         | Untested |
| Vital 100S | 4       | Yes  | Yes         | Untested |
| Vital 200S | 4       | Yes  | Yes         | Untested |
| Eleva 300X | 4       | Yes  | Yes         | Untested |

Only the Core 300S has run on hardware; the rest compile and should work. Vital and Eleva are ESP32-C3, so run `idf.py set-target esp32c3` once before building (see [FLASHING.md](FLASHING.md#esp32-c3-models)).

## In Apple Home

| Feature                    | Shows as                                                     |
| -------------------------- | ----------------------------------------------------------- |
| Power                      | Tile and Siri. Turning on resumes the last mode and speed.  |
| Fan speed                  | Slider, rounded up to the next real speed.                  |
| Auto                       | Mode menu, showing the speed the fan has picked.            |
| Sleep, Display, Child Lock | Three switches.                                             |
| Filter life                | Percentage, with a low warning.                            |
| Air quality                | Level and PM2.5.                                            |
| Pairing                    | Scan a QR code; the phone hands over Wi-Fi over Bluetooth.  |
| Updates                    | Matter OTA from your computer. A bad image rolls back.      |

The purifier's own buttons still work, and Home follows them. Timer, auto profiles and room size are not exposed.

## Install

Open the case, solder five wires, flash over serial. Once.

```bash
cp sdkconfig.local.example sdkconfig.local   # pick the model
idf.py build
./tools/factory.sh                           # this purifier's setup code and token
./tools/flash.sh                             # backs up the stock firmware, then flashes
```

Scan `devices/purifier/secrets/qrcode.png` in Apple Home. Read [FLASHING.md](FLASHING.md) first for the wiring and the stock-firmware backup you will want if you ever go back to VeSync.

## On the purifier

| To               | Do                                                                         |
| ---------------- | -------------------------------------------------------------------------- |
| Factory reset    | Hold On/Off for 15s (turn child lock off first). Clears pairing and Wi-Fi. |
| Reset the filter | Hold Sleep for 3s, until the filter light goes off.                        |

Both are in the [manual](https://files.vesync.com/desc/LEVOIT_Core300S_USER_MANUAL.pdf) (pages 7 and 5). The Wi-Fi light blinks when unpaired or disconnected and is solid when connected; the filter light comes on below 5%. Removing the purifier from Home also puts it back in pairing mode.

## From your computer

| To                                 | Run                                   |
| ---------------------------------- | ------------------------------------- |
| Pair your computer to send updates | `./tools/matter-ota.sh pair <code>`   |
| Update the firmware                | `./tools/matter-ota.sh update`        |
| Set filter life                    | `./tools/filter.sh 60`                |
| Read / follow the log              | `./tools/log.sh` / `./tools/watch.sh` |
| Change the token                   | `./tools/ota.sh --set-token <new>`    |

The first time, put the purifier's IP first, e.g. `./tools/log.sh 192.168.1.50`. The tools remember it.

Updates go over Matter's encrypted, certificate-authenticated connection, the same one Apple Home uses. `pair` adds your computer as a second controller using the code from Turn On Pairing Mode in Home; Home stays paired, and no password crosses the network. You need Node and [pnpm](https://pnpm.io/installation). A new image has to come up with both Wi-Fi and its controller working, or the bootloader rolls back to the old one. Home Assistant's Matter Server can send the same updates (untested; [docs/DESIGN.md](docs/DESIGN.md#updates) has how).

## Security

The firmware holds no secrets, and one build fits every purifier of a model.

`tools/factory.sh` makes a setup code and a token for one purifier under `devices/<name>/secrets/`. The chip keeps only a verifier and a hash, so neither reads back off it. Back that folder up; lose it and you re-flash over serial to make a new code.

Updates need a controller you paired and travel encrypted, but images are not signed: any controller you paired can install any image. The log and filter endpoints are plain HTTP with the token, fine on a home network you trust, not on one you share.

Skip `factory.sh` and the purifier falls back to the public Matter test code, which anyone nearby can pair with, and has no log or filter endpoint.

## Caveats

- Filter life starts at 100% whatever the filter's real age. Set it with `tools/filter.sh`.
- Sleep shows in Home as the lowest speed with the Sleep switch on.
- Rename the three switches once ([how](FLASHING.md#rename-the-switches)); Siri only finds them by the names you give.
- Home Assistant rejects the firmware's test attestation certificate until you enable "test-net DCL" in the Matter Server add-on.

Apple Home adds its own quirks: three-level air quality, a one-time "uncertified accessory" prompt, a slider that only redraws when the speed changed, and no in-app filter reset or update delivery. [docs/APPLE-HOME.md](docs/APPLE-HOME.md) has the evidence.

`CONFIG_LEVOIT_DISPLAY_SWITCH` and `CONFIG_LEVOIT_CHILD_LOCK_SWITCH` drop those two switches if you want fewer tiles.

## More

- [FLASHING.md](FLASHING.md): build, flash, pair, update
- [docs/DESIGN.md](docs/DESIGN.md): how it works, and the purifier's serial protocol
- [docs/APPLE-HOME.md](docs/APPLE-HOME.md): what Apple Home does with a Matter purifier
- [Teardown and engineering demo](https://tadhglewis.github.io/levoit-matter/teardown/): the board, the protocol, the stock cloud, the flash, and Matter. Source in [docs/teardown](docs/teardown/).
- [esphome-levoit-matter](https://github.com/tadhglewis/esphome-levoit-matter): the same purifier as an ESPHome config. Best effort.

## Contributing

Only the Core 300S has been run. If you flash any other model, open an issue with the output of `./tools/log.sh` whether it worked or not. The first status frame is in there, and that is what a model fix needs. `CONFIG_LEVOIT_LOG_FRAMES=y` logs every frame, which is better still.

`./components/levoit_matter/host_test/run.sh` has to pass; it fetches [tuct/levoit](https://github.com/tuct/levoit)'s core and checks the mapping against it. Protocol changes go to [tuct/levoit](https://github.com/tuct/levoit) with a captured frame.

## Credits

The serial protocol comes from [tuct/levoit](https://github.com/tuct/levoit) and [mulcmu/esphome-levoit-core300s](https://github.com/mulcmu/esphome-levoit-core300s). Their captures are the test vectors for the models we cannot test ourselves.

This firmware began with its own decoder. The protocol work is now in [tuct/levoit](https://github.com/tuct/levoit), and this firmware pulls it in as a shared core. Our Core 300S findings (controller 1.0.0) are merged there, [#140](https://github.com/tuct/levoit/pull/140)–[#144](https://github.com/tuct/levoit/pull/144).

MIT. See [LICENSE](LICENSE).
