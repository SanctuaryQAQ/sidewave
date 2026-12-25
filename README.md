<p align="center"><img src="assets/app.svg" width="96" alt="SideWave icon"></p>

<h1 align="center">SideWave</h1>

<p align="center">Turn a second Windows PC into a low-latency extended display over your LAN.</p>

<p align="center"><b>English</b> · <a href="README.zh-CN.md">简体中文</a></p>

> **0.3.1.** Tested from a desktop PC to a laptop, both with NVIDIA GPUs, from 1280×720 to 3840×2160 at 60 to 240 FPS.
> Other GPU vendors and drivers are still being validated.

<p align="center"><img src="docs/images/app.png" width="780" alt="SideWave sender window"></p>

## Highlights

- **A real extended desktop.** The sender adds a virtual monitor; Windows treats the receiver as one more screen.
- **GPU video path.** PyroWave wavelet encoding and decoding on the GPU, SDR full range, 4:2:0 by default with an optional full-colour 4:4:4 mode, 60 / 120 / 165 / 240 FPS.
- **Built for latency.** Captures desktop updates immediately, with optional changed-region frames, tearing-allowed presentation and a receiver hardware cursor.
- **Paired and private.** TLS 1.2 control channel, one-time 16-character pairing code, credentials protected with Windows DPAPI, optional AES-256-GCM video.
- **One file.** The same `SideWave.exe` sends or receives; LAN discovery, tray icon, start with Windows, Chinese and English UI.

## How it works

<p align="center"><img src="docs/images/how-it-works.svg" width="780" alt="Sender captures a virtual display, encodes with PyroWave and streams over UDP to the receiver"></p>

## Requirements

- Windows 10 or 11 x64 on both PCs, with a GPU that supports Vulkan and D3D11.4 shared textures and fences.
- Both PCs on the same LAN segment with the Windows network profile set to **Private**. A wired gigabit link is recommended.
- The sender needs the signed virtual display driver; the app installs it for you.

## Quick start

1. Download `SideWave.exe` on both PCs and double-click it. There is nothing to install. It unpacks itself to `%LOCALAPPDATA%\SideWave\app` and runs from there. The app is not code signed yet, so Windows SmartScreen may ask you to confirm: choose **More info › Run anyway**.
2. On each PC click **Network setup** once and approve the Windows prompt. This allows the app on Private networks only.
3. **On the receiver**, stay in Receive mode (the default on first launch).

   <img src="docs/images/receiver.png" width="640" alt="Receiver window with numbered steps">

   ① Receive mode ② the one-time pairing code, valid for 10 minutes ③ copy it if you want to paste it on the sender.

4. **On the sender**, switch to Send mode and click **Display driver** once to install the virtual display driver.

   <img src="docs/images/sender.png" width="640" alt="Sender window with numbered steps">

   ① Send mode ② pick the receiver, or type its IPv4 address ③ enter the pairing code (first connection only) ④ **Connect** ⑤ choose resolution, frame rate and quality, then **Apply display settings**.

5. A new display appears in Windows. Arrange it in **Settings › Display** and drag windows onto it.

Paired devices reconnect without a code. Closing the window keeps SideWave in the tray; **Exit** stops the video and removes the virtual display.

## Options

| Option | What it does | Default |
| --- | --- | --- |
| Quality | Encoded-data budget of 400 / 600 / 750 / 900 Mbps; capped to 90% of the slower network adapter | 600 Mbps |
| Video encryption | AES-256-GCM for video packets; off sends plaintext UDP with less overhead | Off |
| Low latency display | Presents without waiting for vertical sync; tearing is possible. When off, the receiver paces frames by capture time for a steadier cadence | Off |
| Send changed regions only | Encodes only the part of the desktop that changed; full-screen motion still sends whole frames | Off |
| Receiver hardware cursor | Draws the pointer with the receiver's own cursor instead of inside the video (experimental) | Off |
| Full colour (4:4:4) | Sends colour at full resolution for crisper coloured small text, at about twice the data of the default 4:2:0 | Off |
| Match pointer speed | Adjusts the pointer speed while it is on the second screen, so the mouse covers the same physical distance on both | On |
| Packet loss protection (FEC) | Adds one parity fragment per packet to recover a single lost fragment | Off |
| Send pacing | Spreads each frame's packets evenly at the link speed so a whole-frame burst does not overflow switch or router buffers | On |
| Lower quality on packet loss | Reduces the per-frame data while the receiver keeps losing frames and raises it again once delivery is clean; undone if lowering it does not reduce loss | On |

## Network ports

| Purpose | Protocol / port |
| --- | --- |
| Discovery | UDP 55167 (broadcast) |
| Pairing, control, statistics, clock sync | TLS over TCP 55166 |
| Video | UDP 55165 |

**Network setup** only creates firewall rules for this executable, limited to Private networks and the local subnet. SideWave sends no telemetry and does not check for updates.

## Known limitations

- Not yet validated: other GPU vendors, HDR, rotated displays, several receivers at once, audio. The receiver uses its primary screen.
- Discovery needs both PCs in one broadcast domain. Guest Wi-Fi isolation, VLANs or third-party firewalls can hide the receiver; enter its IP address instead.
- Settings and pairings live in `%LOCALAPPDATA%\SideWave`. Never share that folder: it identifies your paired devices.
- If the link drops during high-bitrate streaming, update the network adapter driver or choose a lower quality budget.

## Build from source

Requirements: Visual Studio 2022 with Desktop development with C++, Windows SDK, Git, CMake 3.27 or later (the Visual Studio "C++ CMake tools" component works) and .NET Framework 4.8.

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

`build.ps1` fetches the pinned upstream PyroWave sources and builds everything into `build\`. Upstream paths are deep, so clone into a short path such as `C:\src\sidewave`, or run `git config --global core.longpaths true`. `tools\package.ps1` creates the release and source zips; `tests\build_tests.ps1` builds the protocol and two-machine test tools.

## Documentation

- [Technical notes](docs/technical-notes.md): runtime behavior, bandwidth control, FEC and latency metrics (Chinese)
- [Protocol](docs/protocol.md) · [Local control API](docs/local-control.md) · [Constant frame cadence](docs/constant-frame-cadence.md) · [Changed-region frames](docs/partial-frames.md) · [Transports](docs/transports.md)

## License

SideWave is released under the [MIT License](LICENSE). PyroWave, Granite, Vulkan headers, Volk, the bundled Noto Sans SC font (SIL OFL 1.1) and the virtual display driver keep their own copyrights and licenses; see `third_party` and the `licenses` folder in the release. The virtual display driver is the officially signed VirtualDrivers build. Its installer keeps the Windows publisher prompt and never changes root certificates, TrustedPublisher or test-signing settings.
