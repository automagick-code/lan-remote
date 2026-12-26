# Source code for these builds

These are unofficial, modified builds. They aren't made, endorsed or supported by the Sunshine, Moonlight or VB-Audio projects.

Both programs are licensed under the GNU General Public License, version 3 (see `LICENSE`). They come with no warranty. The complete source for each build is the official code at the commit below, with the patches from this repository applied:

| Program | Official code | Patches |
|---|---|---|
| Sunshine | [LizardByte/Sunshine at 37ee7d5](https://github.com/LizardByte/Sunshine/tree/37ee7d549391938ab5dc468783fc6dadc23dbc7e) and its submodules | [sunshine-mic.patch](https://github.com/automagick-code/lan-remote/blob/main/patches/sunshine-mic.patch), then [sunshine-local-ui.patch](https://github.com/automagick-code/lan-remote/blob/main/patches/sunshine-local-ui.patch) and [sunshine-clipboard.patch](https://github.com/automagick-code/lan-remote/blob/main/patches/sunshine-clipboard.patch) |
| Moonlight | [moonlight-stream/moonlight-qt at 28629dc](https://github.com/moonlight-stream/moonlight-qt/tree/28629dc17feb53c9195a99a34ab689c6ffb1e6e8) and its submodules | [moonlight-mic.patch](https://github.com/automagick-code/lan-remote/blob/main/patches/moonlight-mic.patch), [moonlight-clipboard.patch](https://github.com/automagick-code/lan-remote/blob/main/patches/moonlight-clipboard.patch) and [moonlight-common-c-mic.patch](https://github.com/automagick-code/lan-remote/blob/main/patches/moonlight-common-c-mic.patch) |

The [build workflows](https://github.com/automagick-code/lan-remote/tree/main/.github/workflows) are the exact scripts that fetch, patch, compile and package them. Moonlight's prebuilt libraries come from [moonlight-qt-deps v20.1](https://github.com/moonlight-stream/moonlight-qt-deps/releases/tag/v20.1), and Sunshine's from its `build-deps` submodule.

The microphone changes were written by [bluegamebits](https://github.com/bluegamebits) and taken unmodified on 2026-12-25. They include SpeexDSP 1.2.1, whose BSD license is in `moonlight-mic.patch` as `speexdsp/COPYING`.

`sunshine-local-ui.patch` was written for this repository on 2026-12-25. It removes the login from Sunshine's settings page and makes the page answer only the PC it runs on.

The two `clipboard` patches and the code in [clipboard](https://github.com/automagick-code/lan-remote/tree/main/clipboard), which both builds include, were written for this repository on 2026-12-26.
