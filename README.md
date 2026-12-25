# lan-remote

Use one Windows PC from another over the local network: keyboard, mouse, video and sound, plus your microphone going back.

It builds two programs from their official source code, with a small reviewed set of changes that adds the microphone:

| Program | Runs on | Official project |
|---|---|---|
| Sunshine | The PC being controlled | [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine) |
| Moonlight | The PC you sit at | [moonlight-stream/moonlight-qt](https://github.com/moonlight-stream/moonlight-qt) |

## What's here

- `versions.env`: the exact official commits we build from.
- `patches/`: everything we add on top. These came from [bluegamebits](https://github.com/bluegamebits) (`v2026.1118.194006-mic` and `v6.2.0-mic.2`) and were read line by line on 2026-12-25. The bundled SpeexDSP code matches the official 1.2.1 release.
- `.github/workflows/`: builds both programs on GitHub's Windows machines. Builds that pass are collected on the Releases page.

## Updating

1. Change the commit in `versions.env`.
2. If a patch no longer applies, fix it and read the difference before building.
3. Check Sunshine's security advisories often. Don't install the official versions over these builds, or the microphone feature goes away.

Never forward Sunshine's ports to the internet.

## Licenses

Sunshine and Moonlight are GPL-3.0, and the patches are under the same terms as the code they change. SpeexDSP is BSD-3-Clause.
