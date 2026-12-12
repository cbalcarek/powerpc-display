# Notes for Claude: building, testing and shipping PowerPC Display

Read this before giving Colin build or release instructions. Every pitfall
below has actually happened. Give exact commands to copy (never placeholders
like `YOUR-MAC.local`), in the order below, and say what success looks like
at each step.

## The machines

- **Colin's Mac:** M1 iMac, "Colins-iMac-2" (Bonjour `Colins-iMac-2.local`),
  newest Xcode (27.x SDK as of Nov 2026). The project folder on it is
  `/Users/colinbalcarek/Downloads/g4display`. When this session is linked to
  that computer, it's mounted in the remote-devices shell as
  `~/mnt/g4display`.
- **The Tiger build machine:** a Mac OS X 10.4 VM in UTM on the M1 (QEMU; it
  reports itself as "Power Mac G4 AGP"). It builds the PowerPC app. Real
  PowerPC Macs: iMac G4 17" ("admin's iMac", 1440x900) and a G3 iBook
  ("Colin Balcarek's iBook", 1024x768, Rage 128).
- **GitHub:** repo `cbalcarek/powerpc-display` (the in-app update check needs it public). Commits go straight to
  `main`, as they have throughout.

## Getting changes onto Colin's Mac

Edit in the cloud copy of the repo, then copy each changed file to his Mac:
stage it under `/mnt/user-data/outputs/...` and run `device_commit_files`.
Copied files lose their execute bit, so afterwards run `chmod 755` on any
`*.command` and `*.sh` you sent, in the remote-devices shell. Check that the
copies match by comparing md5 sums of the source files on both sides.

## Build order: PowerPC app first, then the Mac app

The Mac app bundles `releases/PowerPC-Display-PPC.zip`, so the PowerPC zip
has to reach the Mac before the Mac app is built.

### The easy way (since 2026-11-03): one double-click on each Mac

1. On the M1: double-click **Rebuild Both Apps.command**. It shares the
   folder on port 8000 and waits.
2. In Tiger: double-click **Get Latest and Build.command** in
   `~/g4display/g4`. It runs `update.sh`, which downloads the latest source
   from the M1, builds, and sends the zip back.
   - Before that file exists in Tiger (anything older than this change), run
     once in Tiger's Terminal: `sh ~/g4display/g4/update.sh 10.0.2.2`
3. The M1 window notices the zip, stops sharing, and runs Build Mac App by
   itself (installs and opens the app).

No disc needed. **The Tiger VM reaches the M1 at `10.0.2.2`** (UTM emulated
network; confirmed 2026-11-03; `192.168.64.1` doesn't work for this VM).
`update.sh` remembers the address that worked in `g4/.m1host`.

### The disc way (first setup, or if the network route breaks)

1. On the M1: double-click **Share with PowerPC Mac.command** and leave it
   open (it serves the folder on port 8000 and accepts the built zip).
2. On the M1: double-click **Make ISO for UTM.command**. It writes
   `~/Downloads/g4display.iso`.
   - **Eject the old g4display disc in Tiger first.** If the ISO is replaced
     while Tiger has it mounted, Tiger reads garbage. The symptom: the build
     script fails on line 1 with nonsense like `ists: command not found`
     and README text in the error.
   - Then in UTM, choose the ISO again for the CD drive (restart the VM if
     the disc doesn't appear).
3. In Tiger: open the disc and double-click
   `g4display/g4/Build PowerPC Display.command`. It copies itself off the
   read-only CD to `~/g4display` and builds five steps (pairing code, then
   ppc750, 7400, 7450, 970).
   - Success looks like this:
     - `One app for G3, G4 and G5: ppc750 ppc7400 ppc7450 ppc970`
     - `Sent PowerPC-Display-PPC.zip to your Mac at …`
     - the Share window prints `received releases/PowerPC-Display-PPC.zip`.
4. If the zip didn't arrive, in Tiger run:
   `curl -T ~/g4display/g4/PowerPC-Display-PPC.zip http://10.0.2.2:8000/releases/PowerPC-Display-PPC.zip`
   - On 2026-11-02 the automatic send failed but this command worked. The
     likely cause was the old 60-second limit on the upload (the VM's
     emulated network is slow), now raised to 15 minutes.
   - "couldn't connect" while Share is running points at the Mac's firewall
     blocking `python3`.
5. `update.sh` must run from `~/g4display/g4`, never from the read-only CD.

### 2. Mac app (on the M1)

Double-click **Build Mac App.command**. It builds arm64 and x86_64
separately (`host/build-app.sh`, each in `.build/<arch>` with an explicit
`<arch>-apple-macosx12.3` triple), joins them with lipo, signs with the
local certificate, installs to /Applications, and writes
`releases/PowerPC-Display-Mac.zip`.

- Success looks like:
  - `Built for: x86_64 arm64`
  - `Runs on macOS 12.3 and later.` (lowered from 14 on 2026-11-14 for
    Colin's 2013 Mac Pro on Monterey: sound needs 13, muting it on the Mac
    needs 14.2, Launch at login needs 13; all checked with `#available`)
- **After any Xcode update** the first build stops at the licence:
  `Agreeing to the Xcode and Apple SDKs license requires admin privileges`.
  Fix: `sudo xcodebuild -license accept` in Terminal, then build again.
- Newer Xcodes put every architecture in `.build/out`, which is why each
  build has its own scratch path; otherwise lipo fails with "same
  architectures".
- Harmless warnings: `g4nacl.c … loses integer precision`,
  `AppUpdater … Sendable`, and `x86_64 architecture is deprecated`.

### 3. The PowerPC Macs

They update from the M1: open PowerPC Display on the G4 or G3, let the M1
connect, and choose **Install Update…**. If it's greyed out, Disconnect and
then Connect from the M1 (the offer is made on connect, and rechecked every
30 s).

## Releases

- Attach exactly `PowerPC-Display-Mac.zip` (Universal; `-M1.zip` in 0.11
  and 0.12) and `PowerPC-Display-PPC.zip`.
- Never attach both `-M1` and `-Mac`: 0.12's updater would prefer `-M1`.
- Versions are set in `host/build-app.sh` and
  `g4/Build PowerPC Display.command` (CFBundleShortVersionString and
  CFBundleVersion). Published so far: up to v0.14 (check `gh api
  repos/cbalcarek/powerpc-display/releases`); 0.15 is next. Bump both files
  for every release: the updater only offers a newer version.
- The updater counts pre-releases too (only drafts are skipped), so marking
  one pre-release doesn't keep it from installed copies.
- `gh` here has no working token, so Colin publishes releases himself from
  the prefilled link.
- Give release notes plus a prefilled
  `https://github.com/cbalcarek/powerpc-display/releases/new?tag=…&title=…&body=…`
  link.

## Mac OS 9 receiver (`os9/`, built here in the cloud, not on Colin's Macs)

- Toolchain: Retro68 PowerPC with Multiversal interfaces, at
  `/home/claude/Retro68-build/toolchain` (takes ~1.5 h to build on 2 cores:
  `../Retro68/build-toolchain.bash --no-68k --no-carbon --multiversal`; needs
  `libboost-{filesystem,program-options,wave,thread,regex,system,test}-dev`).
  A fresh container won't have it.
- Build: `RETRO68=/home/claude/Retro68-build/toolchain sh os9/build.sh` →
  `releases/PowerPC-Display-OS9.bin` and `.dsk`. Copy those to Colin's Mac's
  `releases/` with `device_commit_files` (releases/ isn't in git).
- Test the core without a Mac: `sh os9/test/run.sh` (Linux, against the fake
  Macs). It can't be run in an emulator here (no Mac OS 9 image).
- Multiversal puts the whole Toolbox in `Multiverse.h`; it lacks
  `Microseconds` (declared in mac9.c) and MacTCP's UDP parameter block
  (`UDPiopb9`, custom). Everything imports from InterfaceLib only.
- The Mac app finds OS 9 Macs by UDP broadcast "PPCD?" on port 5960
  (`g4_probe_classic`); OS 9 has no Bonjour and can't resolve `.local` names,
  which is why the Share window prints the M1's IP for it.
- Colin installs it by downloading the .bin in an OS 9 browser from the Share
  window's address; StuffIt Expander decodes it. No automatic updates.
- Attach `PowerPC-Display-OS9.bin` to releases too; the updaters ignore it.
- Colin's OS 9 Mac is a Twentieth Anniversary Mac ("Mac20": 603e 250 MHz,
  800x600 thousands of colours, 10BASE-T card), on a direct cable to the
  M1's Ethernet: M1 `10.99.0.1`, TAM `10.99.0.2`, both set manually (with
  169.254 self-assigned addresses macOS sends link-local traffic out of Wi-Fi).
  Over that cable the TAM downloads from the Share window at
  `http://10.99.0.1:8000/releases/PowerPC-Display-OS9.bin`.
- Video at 16-bit (0.15+): the decoder paints YUV/YUVH into 16-bit, and the Mac
  maps "smooth" to half resolution for 16-bit receivers. `os9/test/run.sh`
  checks the receiver's final screen equals the Mac's model byte for byte.

## Checking work here (Linux cloud session)

- Swift can't be compiled here. Review it carefully, because Colin's build
  is the first compile. Watch for things newer Xcode flags: NSLock in async
  functions, and Sendable captures.
- `test/test_codec.c`: build with
  `gcc -O2 -I host/Sources/CCodec/include test/test_codec.c host/Sources/CCodec/g4codec.c host/Sources/CCodec/g4yuv_altivec.c -lm`.
  `./a.out audio` runs just the sound test; the full suite takes a few
  minutes.
- `sh test/sim/run.sh` runs the PowerPC client against fake Tiger APIs and a
  fake Mac: keyboard/mouse signing, sound playback, the picture stream, and
  diagnostics (log lines, snapshot vs the encoder's model, benchmark).
- Big-endian check: `powerpc-linux-gnu-gcc -static -mcpu=750` and `qemu-ppc -cpu 750`
  (both installed) run codec code as a G3 would.
- Tiger's gcc 4.0 limits: C89-style declarations at the top of blocks, no
  `__sync` builtins (use `OSMemoryBarrier`), and it can run out of memory on
  big AltiVec files (that's why AltiVec lives in `g4yuv_altivec.c`).

## Troubleshooting a live session (0.15+: run tests yourself)

With Diagnostics on (the default; a switch in the Mac app's window), the Mac
app keeps logs and runs tests in the project folder's `logs/`, which the
device bridge can read and write (`~/mnt/g4display/logs/`):

- `mac.log`: everything the Mac app logs, timestamped. Stats lines every ~2 s
  while sending start with the PowerPC Mac's name: `“admin's iMac”: 24.0 fps …`.
- `ppc-<name>.log` (e.g. `ppc-admin-s-imac.log`): the PowerPC Mac's own log
  (PowerPC app 0.15+), sent over the connection while connected. It includes
  its stats lines and, with sound playing, `sound: N packets, ran dry …`.
- Run a test: write its name (and optionally part of a PowerPC Mac's name) to
  `logs/run-test.txt` in the remote-devices shell, e.g.
  `echo "scroll admin" > ~/mnt/g4display/logs/run-test.txt`
  The app picks it up within 2 s and deletes it. `logs/test-status.txt` says
  `running …`, then `done: <test> → results/<time>-<test>.txt`.
  - `status`: versions, settings, each PowerPC Mac's state, recent log
  - `scroll`: a page of text on that Mac's screen, scrolled at 120, 360 and
    960 px/s for ~11 s each; per-phase averages from both Macs (fps, KB/s,
    frame→screen, decode, GPU wait, upload) plus the raw lines. ~40 s
  - `video`: an 854x480 moving picture for 20 s; which video quality the
    link held. ~20 s
  - `decode`: the PowerPC Mac's own benchmark (no network): decode ms for a
    full screen of text and photo, 854x480 video at 4:2:2 and half
    resolution, and full-screen drawing ms. It stops answering pings
    meanwhile; the Mac allows that.
  - `picture`: the PowerPC Mac's framebuffer (every 2nd pixel) compared with
    what the Mac's encoder says it should hold; exact match expected. Writes
    `-powerpc.png` and `-mac.png` beside the results (stage them to look).
  - `sound`: a 440 Hz tone for 8 s, switching sound to that Mac for the test.
  - `stop`: ends a running test.
- Tests put windows on the PowerPC Mac's screen and briefly load both Macs:
  ask Colin before running them while he's using it. `status` and reading
  logs are always fine.
- The device bridge can't delete files; the app removes `run-test.txt` itself.
- Older PowerPC apps (before 0.15) don't send logs or answer `decode`/`picture`.

Before 0.15, or if Diagnostics is off: ask Colin to run this on the M1 after
reproducing the problem:

```
log show --predicate 'subsystem == "local.ppcdisplay.host"' --last 15m > ~/Downloads/g4display/m1-log.txt
```

The PowerPC Mac's own log is also in Performance › Open Log on it
(`~/Library/Logs/PowerPC Display.log`).
