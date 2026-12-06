<p align="center">
  <img src="docs/icon.png" width="120" height="120" alt="Henge">
</p>

<h1 align="center">Henge</h1>

<p align="center">macOS on your iPhone and iPad.</p>

<p align="center">
  <a href="#install">Install</a>
  ·
  <a href="docs/architecture.md">How it works</a>
  ·
  <a href="https://itslevii.dev">Website</a>
  ·
  <a href="https://github.com/Leviidev/Henge/releases">Releases</a>
</p>

<p align="center">
  <a href="https://github.com/Leviidev/Henge/releases"><img src="https://img.shields.io/github/downloads/Leviidev/Henge/total?style=flat-square&color=2E6BFF&labelColor=111111" alt="Downloads"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/Leviidev/Henge?style=flat-square&color=2E6BFF&labelColor=111111" alt="GPL-2.0-or-later"></a>
</p>

Download macOS, install it on the device, and use it.

- **Own emulator** — iOS gives apps no hypervisor, so Henge runs the Mac's arm64 code through its own JIT, with its own MMU and devices. It doesn't use QEMU or Virtualization.framework.
- **Installs on the device** — Henge downloads Apple's restore image and restores it the way a Mac does. No Mac needed, and nothing is decrypted or patched.
- **Graphics** — macOS draws through a virtual GPU, and Henge replays its commands with Metal. Safari and Electron apps like Discord draw on it.
- **Touch** — The screen is a Magic Trackpad 2: two fingers to scroll, and the Mac's own gestures work on it — three-finger swipes for Spaces and Mission Control and more. The volume buttons are its buttons: up clicks, down right-clicks, hold to drag. Esc, Tab, Control, Option and Command sit above the keyboard.
- **Keyboard and mouse** — On iPad, a Magic Keyboard or a Bluetooth keyboard and mouse drive the Mac directly.
- **External display** — During a Mac session, connect a display with a video-capable USB-C cable or a USB-C/HDMI dock. The mode activates automatically: the monitor shows the Mac, while the iPhone or iPad keeps its trackpad and keyboard controls. Disconnect to return the image to the device. The existing guest resolution is preserved. On iOS 17–26 the same happens through an older iOS route, not yet tried on hardware; outside a Mac session the display mirrors the device. USB-C video is user-confirmed on an iPhone 17 Pro running iOS 27 (development build 0.1/2).
- **Sharing** — Copy and paste between macOS and the device, and a shared folder that shows up in Files and on the Mac.
- **Fits the screen** — On iPad, a new Mac gets a screen the shape of the iPad's, so there are no black bars.

On an iPhone 17 Pro, macOS reaches the lock screen in about 15 seconds. Discord installs, opens in about 15 seconds, logs in and sends messages.

## Install

Sideload `Henge.ipa` from [Releases](https://github.com/Leviidev/Henge/releases) with SideStore or AltStore, or install `Henge.tipa` with TrollStore or TrollStore Lite. To get updates in SideStore or AltStore, add Henge's source, `https://raw.githubusercontent.com/Leviidev/Henge/main/repo.json`, or `https://itslevii.dev/repo.json` for all of Leviidev's apps. iOS or iPadOS 17 or later, on an A14 or M1 chip or newer. So far it's tested only on an iPhone 17 Pro: iPad support is new and hasn't run on a real iPad yet.

- **JIT** is required: StikDebug, TrollStore (which stops at iOS 17.0), TrollStore Lite (which needs a jailbreak), a jailbreak on its own, or the StikJIT helper built into Henge (iOS 26 or later).
- **Storage:** about 43 GB free for macOS Sequoia. That's 17 GB for the download, which you can delete afterwards, and 26 GB for the Mac.
- **Memory:** a Mac gets 4, 6 or 8 GB. Sign Henge with the increased memory limit entitlement if your certificate has it.

Then open the Install tab, pick macOS Sequoia 15.6.1, and keep Henge open with the device plugged in. Tahoe 26.6.2 and macOS 27.2 are offered too: both install and run on an iPhone 17 Pro, though Tahoe's first setup is slow and macOS 27 is the slowest (Safari's pages may stay blank on it). Sonoma 14.6.1 and Ventura 13.6 are smaller downloads (14.1 and 12.3 GB) for devices short on storage: they install, set up, and run Safari (both tested on an iPhone 17 Pro). Monterey isn't offered yet: it installs, but its desktop never appears.

## Sharing with the Mac

Do this once for each Mac: open Terminal on the Mac, then in Henge open Details and tap **Type the Set Up Command**. Press Return on the Mac, and choose Allow when macOS asks about `henge-agent` and local networks. It needs the Mac's keyboard layout to be U.S.

Then a Henge folder in the Mac's home folder is the same folder as Files › Henge › Shared. What you copy on the Mac is copied on the device too, and the paste button pastes from the device into the Mac.

## Known limits

- Signing in to an Apple Account inside macOS fails with a verification error (diagnosed in [this fork](#this-fork-guest-identity--field-tuning): the guest cannot obtain a Basic Attestation Identity).
- Graphics are tested on macOS's own apps, Chrome, Firefox, VS Code and Discord. Other apps may draw wrongly.
- On macOS Sonoma, switching to a dynamic wallpaper (such as Sonoma) can stop the screen updating; opening any app brings it back. On Ventura, the Calendar icon in the Dock is missing its date.
- For the first few minutes after you log in, macOS is busy starting up in the background, so apps open more slowly.
- Only one Mac can start per launch. Quit Henge and open it again to start another, and to start one again after restarting or shutting down macOS.
- iPadOS keeps some keyboard shortcuts for itself, such as Command-Tab.
- It's emulation, so it runs slower than a real Mac.

## This fork: guest identity & field tuning

Branch `feat/guest-identity` — a build used in the field on an iPad (iPad15,5, iPadOS 27.2.1) through LiveContainer with JIT. What it adds and what it learned on top of upstream `main`:

### Guest identity (`dt_fixup`)

- `vmm-present` is zeroed in the device tree, so the guest reports `kern.hv_vmm_present=0` like real hardware. XNU reads the property with `IODTGetDefault` (`bsd/kern/hvg_sysctl.h`); Apple's sign-in and attestation chain reads a 1 as "this is a VM" and refuses the Apple ID.
- The VM's SKU stamps — product-type (`VirtualMac2,1`), sub-type, model-number and product-description strings — are rewritten in place to the machine's identity from `machines.json` (`productName`, `modelID`, `socName`, `mac`, `serial`). `system_profiler`, `ioreg` and `sysctl` then report a real Mac.
- The patch is idempotent and re-applies if iBoot puts a value back. The scan thread stops after 120 s; `device tree: giving up after 120 s (N rewritten)` in the log is the normal end of a successful patch, not an error.
- Serial choice: use the serial of hardware you own (here: the host device's own serial, read from the device). Apple serials are globally unique per device, so it cannot belong to someone else's Mac, and there is no ownership conflict.
- Guest RAM: when the device cannot hand out the requested size, the engine retries smaller instead of failing to boot (`f162267`).

### Apple Account sign-in: diagnosis

The known limit ("sign-in fails with a verification error") was investigated on a macOS 27.2 guest:

- The network is **not** the cause: DNS, TLS to `gs.apple.com` / `idmsa.apple.com` / `courier.push.apple.com`, the clock, and push port 5223 were all verified working inside the guest.
- The guest's `akd` log shows the real failure: `VMHostBAASigning` fails with a `com.apple.MobileActivation.ErrorDomain` error — the guest cannot obtain a Basic Attestation Identity, so Apple's auth server rejects the sign-in. The same failure shape is reported for macOS 27.2 guests in [openai/tart#1420](https://github.com/openai/tart/issues/1420).
- Consequence: fixing this needs the engine to provide the platform identity service Apple expects. It is not a settings, network or identity-string issue.

### Performance tuning (`henge-env.txt`)

`Documents/henge-env.txt` (one `KEY=VALUE` per line, `#` comments, `{Documents}` expands to the app's Documents folder) overrides engine knobs before **every** Mac start — no rebuild or relaunch needed. Field findings on an M1 iPad:

- Screen mode **Performance** instead of Retina: ~30 % fewer pixels and a noticeably smoother guest; applies at the next Mac start.
- `HV_WFI_SPIN=50` (idle CPUs watch 50 µs for work before sleeping): fewer latency spikes.
- `HV_SUPERBLOCKS=1`: **avoid on macOS 27.2** — it caused a deterministic `watchdogd[384] exited` kernel panic ~30–60 s after boot, reproduced twice. Guest RAM pressure was ruled out by the panic log (compressor 0 %, no swap).
- Thermal: a long session throttles the iPad itself ("thermal Hot — performance reduced" in the Details panel). After a cool-down the guest returned to 100k–270k blocks/s, versus 2k–20k blocks/s while throttled.

### Restart crash fix (`320e4fc`)

When the guest rebooted (e.g. after a kernel panic), Henge itself could die with SIGSEGV inside the device-tree scan thread: `hv_vm_destroy()` frees the guest RAM, but the detached scan thread kept reading it. The thread is now stopped synchronously before the RAM goes away (`hv_dt_fixup_stop()` waits for it to exit; `hv_dt_fixup_start()` refuses to re-point at RAM under a running thread). Covered by a threaded regression test.

## Screenshots

<table>
  <tr>
    <td align="center" colspan="3"><img src="Screenshots/ipad.jpg" alt="Discord on an iPad"><br><sub>iPad</sub></td>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="Screenshots/macs.png" alt="Macs"><br><sub>Macs</sub></td>
    <td align="center" width="33%"><img src="Screenshots/trackpad.png" alt="Trackpad"><br><sub>Trackpad</sub></td>
    <td align="center" width="33%"><img src="Screenshots/install.png" alt="Install macOS"><br><sub>Install macOS</sub></td>
  </tr>
</table>

<sub>Captured on a Mac: the app's own screens with sample data, at iPad and iPhone sizes, showing a frame from Henge's renderer.</sub>

## Building

To use Henge, install the [latest release](https://github.com/Leviidev/Henge/releases). Every change lands on `main` as it's made, so `main` can be unfinished between releases.

On a Mac with Xcode 27 or later and `xcodegen`. Henge takes StikJIT, on-device pairing, libslirp and glib from a built [Husk](https://github.com/Leviidev/Husk) checkout at `~/Documents/Coding/Husk` (set `HUSK` to use another path):

```bash
ios/scripts/fetch_deps.sh
tools/build_ios_restore.sh
make ios-lib
ios/scripts/package_ipa.sh
```

That produces `~/Desktop/Henge.ipa`, and `package_ipa.sh --trollstore` writes `Henge.tipa`.

`make` builds the engine for the Mac, `build/hengevm`, and `make test` runs its tests.

## Licence

GPL-2.0-or-later. Henge compiles in usbmuxd (GPLv2 or GPLv3) and code from Husk (GPL-2.0-or-later), so the shipped binary is a combined GPL work. It cannot go on the App Store. See [docs/licensing.md](docs/licensing.md).

macOS and the Mac's boot ROM are Apple's and aren't part of Henge. Henge downloads both from Apple when you install.
