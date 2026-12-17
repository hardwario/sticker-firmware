# STICKER payload codec

| file | |
|---|---|
| `decoder.js` | Source of the LoRaWAN codec for FW >= 2.0, comments stripped (protocol docs in `doc/`) (TTN / TTS / ChirpStack: `decodeUplink`, `encodeDownlink`, `decodeDownlink`). Edit this one. |
| `decoder.tts.js` | **Upload this one** as the payload formatter (TTS / ChirpStack). Built by CI from `decoder.js`, minified (size and headroom to the 38 kB CI cap printed by `npm run check:tts`; the TTS formatter limit is ~40 kB). |
| `decoder-v1.js` | Frozen codec for FW v1.x (v1.3 bitmap on fPort 1, v1.4 history). Upload `decoder-v1.tts.js` only to applications with v1.x devices (#595). |
| `p2p.js` | Hub (raw LoRa P2P) envelope decoder, uses `decoder.js`. |
| `calibration.js` | Calibration helpers. |

`decoder.tts.js` / `decoder-v1.tts.js` are not committed: CI builds them (`build.js`)
(`npm run check:tts`: build, size cap 38 kB, the same tests), uploads them as the
`hio-sticker-decoder-tts` artifact of every run and attaches it to a release
(with their SHA256 in `SHA256SUMS`). Local build:

```sh
npm run build      # decoder.tts.js + decoder-v1.tts.js (terser 5.46.1), sizes and headroom
npm test           # tests on decoder.js
npm run test:tts   # the same tests on the minified builds
```
