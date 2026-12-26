# lan-remote

Use one Windows PC from another over the local network: keyboard, mouse, video and sound, your microphone going back, and copy and paste both ways.

## Install

On each PC, starting with the one you want to control, open **Terminal**, **PowerShell** or **Command Prompt**, paste this and press Enter:

```
powershell -NoProfile -ExecutionPolicy Bypass -Command "irm https://raw.githubusercontent.com/automagick-code/lan-remote/main/install.ps1 | iex"
```

It asks which PC you're on, checks what's already installed and adds only what's missing. Run it again any time to update or repair: it remembers which PC it's on and keeps your settings and pairing. Close Moonlight first.

Still done by hand: approving the Windows prompts, clicking past one certificate warning, and typing the pairing PIN once.

To skip the questions, run this in PowerShell:

```powershell
$setup = [scriptblock]::Create((irm https://raw.githubusercontent.com/automagick-code/lan-remote/main/install.ps1))
& $setup -Role Host
& $setup -Role Client -HostName OTHER-PC
```

## Copy, paste and drag

Text, images, files and folders copy and paste between the PCs in both directions, with the usual keys. You can also drag files onto the stream window, or out of it to your own desktop or folders. Files are always copied, never moved.

- **Your clipboard stays yours until you paste.** The controlled PC hears only that you copied something and what kind it is (text, image or files), and only once the stream window is in use. The contents are sent for five seconds after you press Ctrl+V, Ctrl+Shift+V or Shift+Insert in the stream window, or left-click there after a right-click. During that time any program on the controlled PC can read them. Other ways to paste, such as a toolbar button or a single right-click in a terminal, don't work for things you copied on your own PC.
- **The other way round is open.** What you copy on the controlled PC can be read by any program on your own PC, like a normal copy.
- **Pasted files go into folders.** Paste into Explorer or onto the desktop, not straight into another program such as a chat window.
- **Dragging out needs the pointer to leave the window**, so it doesn't work in full screen on a single monitor.
- Copied things can't be pasted any more after you disconnect.

It uses the same paired and encrypted connection as the rest, on Sunshine's existing port.

## Run it without a monitor

On the PC you control, with its monitor still connected, paste this:

```
powershell -NoProfile -ExecutionPolicy Bypass -Command "irm https://raw.githubusercontent.com/automagick-code/lan-remote/main/headless.ps1 | iex"
```

It adds a virtual 1920 x 1080 screen. Windows switches to it when no monitor is connected, and back when one is. While a monitor is connected, the virtual screen stays off.

To undo it, connect a monitor, run the same command and type `remove`. Run it again if you change monitors and the virtual screen shows up beside the new one.

The screen comes from [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) 26.12.2 (MIT license, signed by SignPath Foundation), downloaded from its own releases page and checked against a fixed checksum. It runs outside the Windows kernel and links no networking libraries. Any program on that PC can change the virtual screen's settings.

## Sunshine's settings

Open them from the Sunshine icon near the clock, or from the Start menu. They have no login and only open on the PC Sunshine runs on: nothing on your network can reach them. Any program running on that PC can change them, so treat it like any other app you're signed in to.

Other PCs still have to pair with a PIN before they can connect.

## How it works

It builds two programs from their official source code, with a small set of changes that adds the microphone and the shared clipboard, and removes the login from Sunshine's settings:

| Program | Runs on | Official project |
|---|---|---|
| Sunshine | The PC being controlled | [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine) |
| Moonlight | The PC you sit at | [moonlight-stream/moonlight-qt](https://github.com/moonlight-stream/moonlight-qt) |

## What's here

- `versions.env`: the exact official commits we build from.
- `patches/`: everything we add on top. `sunshine-local-ui.patch` is our own and limits Sunshine's settings to the PC it runs on. The two `clipboard` patches are also our own. The microphone patches came from [bluegamebits](https://github.com/bluegamebits) (`v2026.1118.194006-mic` and `v6.2.0-mic.2`) and were read line by line on 2026-12-25. The bundled SpeexDSP code matches the official 1.2.1 release.
- `clipboard/`: the shared clipboard, used by both programs, and its tests.
- `install.ps1`: the installer.
- `headless.ps1`: adds or removes the virtual screen.
- `.github/workflows/`: builds both programs on GitHub's Windows machines. Builds that pass are collected on the Releases page.

## Updating

1. Change the commit in `versions.env` and in `SOURCE.md`.
2. If a patch no longer applies, fix it and read the difference before building.
3. Check Sunshine's security advisories often. Don't install the official versions over these builds, or these changes go away.

Never forward Sunshine's ports to the internet.

## Licenses

Unofficial builds, not supported by the original projects. Sunshine and Moonlight are GPL-3.0 (see `LICENSE`), and everything else here is shared under the same license. [SOURCE.md](SOURCE.md) says where the full source is. The installer downloads VB-CABLE from VB-Audio's own site, under their terms; it isn't part of this repo.
