# STM32 Mouse & Keyboard to USB Gamepad Bridge

Turn any USB keyboard and mouse into a USB gamepad using an **STM32MP157F-DK1** development board. The board reads evdev input from the keyboard/mouse, processes it through an aim-assist pipeline, and outputs standard USB HID gamepad reports over USB OTG. Your PC sees a real gamepad — works with any game, no drivers needed.

## Versions

| Version | Folder | Description |
|---------|--------|-------------|
| **v1** | `v1/` | Core bridge — keyboard/mouse → gamepad. Single USB HID device. |
| **v3** | `v3/` | v1 + **Caps Lock toggle** to switch between controller mode and raw mouse & keyboard passthrough. Three USB HID devices (gamepad + keyboard + mouse). |

Both versions use the same aim pipeline. v3 adds only the mode toggle and the extra HID devices — the controller feel is identical to v1.

---

## Hardware Required

| Item | Details |
|------|---------|
| **STM32MP157F-DK1** | Dual Cortex-A7 development board with USB OTG |
| **USB-C cable** | Connects STM32 OTG port (CN7, labeled "USB OTG") to your PC |
| **USB hub** (optional) | If you need to plug both keyboard and mouse into the STM32's single USB-A port (CN1) |
| **Micro-USB cable** | For serial console / power (CN11, labeled "ST-LINK") — also powers the board |
| **Ethernet cable** | For SSH access from your PC to the STM32 (CN3) — or use WiFi if configured |
| **USB keyboard** | Any standard USB keyboard |
| **USB mouse** | Any standard USB mouse |
| **MicroSD card** (≥8GB) | For the OpenSTLinux image |

### Cable connections

```
┌──────────────────────────┐
│     STM32MP157F-DK1      │
│                          │
│  CN1 (USB-A) ◄── keyboard + mouse (via hub or use both USB-A ports)
│                          │
│  CN7 (USB-C OTG) ──────►  PC  (gamepad appears here)
│                          │
│  CN3 (Ethernet) ────────►  Router/PC (for SSH)
│                          │
│  CN11 (Micro-USB) ◄────── Power / ST-LINK debug
└──────────────────────────┘
```

- The **USB-C OTG port (CN7)** is what makes the STM32 appear as a gamepad to your PC
- The **USB-A port(s) (CN1)** are where you plug in the input devices (keyboard, mouse)
- **Ethernet** is for SSH access to deploy and manage the bridge
- The **Micro-USB (CN11)** powers the board and optionally provides serial console via ST-LINK

---

## Software Prerequisites

### On the STM32

The board must be running **OpenSTLinux** (Yocto-based, tested with **scarthgap** release).

#### Flashing OpenSTLinux

1. Download the STM32MP1 OpenSTLinux starter package from [ST's website](https://www.st.com/en/embedded-software/stm32mp1starter.html)
2. Use **STM32CubeProgrammer** to flash the image to the MicroSD card
3. Insert the MicroSD card into the STM32 and boot

#### Verifying the board is ready

SSH into the board:

```bash
ssh root@<board-ip>
```

Check that the USB OTG controller exists:

```bash
ls /sys/class/udc/
# Should show: 49000000.usb-otg
```

Check that configfs is mountable:

```bash
mount -t configfs none /sys/kernel/config 2>/dev/null || true
ls /sys/kernel/config/
# Should show: usb_gadget/
```

Check that HID gadget kernel modules are available:

```bash
modprobe libcomposite
modprobe usb_f_hid
# Both should succeed silently
```

### On your PC (Windows — build machine)

- **Docker Desktop** — for cross-compiling the ARM binary
- **SSH client** — built into Windows 10/11 (`ssh` and `scp` in PowerShell)
- **Git** — for cloning this repo

---

## Build the Cross-Compiler Docker Image

You only need to do this once. This creates a Docker image with the ARM cross-compiler:

```powershell
# From any directory
docker build -t arm-cross-builder -f - . <<'EOF'
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y gcc-arm-linux-gnueabihf && rm -rf /var/lib/apt/lists/*
WORKDIR /build
EOF
```

Or on Windows PowerShell (which doesn't support `<<`), create a file called `Dockerfile.builder`:

```dockerfile
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y gcc-arm-linux-gnueabihf && rm -rf /var/lib/apt/lists/*
WORKDIR /build
```

Then build:

```powershell
docker build -t arm-cross-builder -f Dockerfile.builder .
```

---

## Quick Start (v3 — recommended)

### 1. Clone this repo

```powershell
git clone https://github.com/DerkOttersberg/stm32-mkb-gamepad.git
cd stm32-mkb-gamepad/v3
```

### 2. Compile

```powershell
docker run --rm -v "${PWD}:/build" arm-cross-builder arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -Wpedantic -static -o stm32-mkb-bridge-v3 bridge.c -lm
```

This produces `stm32-mkb-bridge-v3` — a static ARM ELF32 binary (~678 KB).

### 3. Upload to the STM32

Replace `<board-ip>` with your board's IP address throughout.

```powershell
# Upload the binary
scp stm32-mkb-bridge-v3 root@<board-ip>:/usr/local/bin/stm32-mkb-bridge-v3

# Upload the USB gadget setup script
scp stm32-hid-gamepad-v3.sh root@<board-ip>:/usr/local/bin/stm32-hid-gamepad-v3.sh

# Upload the systemd service files
scp stm32-hid-gamepad-v3.service root@<board-ip>:/etc/systemd/system/stm32-hid-gamepad-v3.service
scp stm32-mkb-bridge-v3.service root@<board-ip>:/etc/systemd/system/stm32-mkb-bridge-v3.service
```

### 4. Set permissions and enable on boot

```bash
ssh root@<board-ip>
chmod +x /usr/local/bin/stm32-mkb-bridge-v3 /usr/local/bin/stm32-hid-gamepad-v3.sh
systemctl daemon-reload
systemctl enable stm32-hid-gamepad-v3
systemctl enable stm32-mkb-bridge-v3
```

### 5. Start (or reboot the board)

```bash
systemctl start stm32-hid-gamepad-v3
sleep 1
systemctl start stm32-mkb-bridge-v3
```

Or simply:

```bash
reboot
```

Both services start automatically on boot.

### 6. Verify on your PC

After starting the services (or rebooting), check that your PC sees the gamepad:

- **Windows**: Open **Settings → Bluetooth & devices → Devices** — look for "STM32 HID Bridge v3"
- **Windows**: Open **joy.cpl** (run dialog → `joy.cpl`) — the gamepad should appear
- **Linux**: Run `lsusb` — look for `1d6b:0104`
- **Linux**: Check `ls /dev/input/js*` or use `jstest`

---

## Quick Start (v1 — gamepad only)

### 1. Compile

```powershell
cd v1
docker run --rm -v "${PWD}:/build" arm-cross-builder arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -Wpedantic -static -o stm32-mkb-bridge bridge.c -lm
```

### 2. Upload

```powershell
scp stm32-mkb-bridge root@<board-ip>:/usr/local/bin/stm32-mkb-bridge
scp stm32-hid-gamepad.sh root@<board-ip>:/usr/local/bin/stm32-hid-gamepad.sh
scp stm32-hid-gamepad.service root@<board-ip>:/etc/systemd/system/stm32-hid-gamepad.service
scp stm32-mkb-bridge.service root@<board-ip>:/etc/systemd/system/stm32-mkb-bridge.service
```

### 3. Enable and start

```bash
ssh root@<board-ip>
chmod +x /usr/local/bin/stm32-mkb-bridge /usr/local/bin/stm32-hid-gamepad.sh
systemctl daemon-reload
systemctl enable stm32-hid-gamepad
systemctl enable stm32-mkb-bridge
systemctl start stm32-hid-gamepad
sleep 1
systemctl start stm32-mkb-bridge
```

---

## How the USB Gadget Works

The STM32MP157F has a USB OTG controller that can act as a USB **device** (not just a host). We use Linux's **USB Gadget ConfigFS** to create a virtual HID device at runtime — no custom kernel driver needed.

### What happens at boot

1. `stm32-hid-gamepad*.service` runs the gadget setup shell script
2. The script loads kernel modules (`libcomposite`, `usb_f_hid`)
3. It creates a USB gadget via ConfigFS at `/sys/kernel/config/usb_gadget/gamepad`
4. It writes HID report descriptors (telling the host "I'm a gamepad / keyboard / mouse")
5. It binds to the UDC (USB Device Controller) `49000000.usb-otg`
6. This creates `/dev/hidg0` (and `/dev/hidg1`, `/dev/hidg2` for v3)
7. The bridge daemon opens these devices and writes HID reports to them

### v1 creates

| Device | Type |
|--------|------|
| `/dev/hidg0` | Gamepad (8-byte reports) |

### v3 creates

| Device | Type |
|--------|------|
| `/dev/hidg0` | Gamepad (8-byte reports) |
| `/dev/hidg1` | Keyboard — boot protocol (8-byte reports) |
| `/dev/hidg2` | Mouse — boot protocol (4-byte reports) |

---

## How the Bridge Daemon Works

The bridge daemon is a C program that runs as a real-time process:

1. **Input**: Opens evdev devices (`/dev/input/by-id/*-event-kbd`, `*-event-mouse`) via `epoll`
2. **Processing**: Every 1ms (1 kHz `timerfd` loop):
   - Reads accumulated mouse deltas and key states
   - Applies sensitivity scaling
   - Runs a 4-sample weighted history filter (smoothing)
   - Applies a two-zone response curve (precision zone + turn zone)
   - Applies flick boost for fast swipes
   - Applies accel/decel output smoothing
   - Clamps to gamepad axis range (0-255)
3. **Output**: Writes 8-byte HID reports to `/dev/hidg0`

### Real-time features

- **SCHED_FIFO priority 50** — kernel gives it priority over normal tasks
- **CPU affinity core 0** (v3) — no core migration jitter
- **mlockall** (v3) — all memory locked, no page faults
- **USB autosuspend disabled** (v3) — prevents HID endpoint sleep
- **timerfd + epoll** — no busy-waiting, deterministic wakeup

---

## v3 Mode Toggle (Caps Lock)

Press **Caps Lock** at any time to toggle between:

| Mode | What happens |
|------|-------------|
| **Controller** (default) | All keys/mouse → gamepad HID reports. Your PC sees only a gamepad. |
| **Mouse & Keyboard** | Keyboard → USB keyboard, mouse → USB mouse. Raw passthrough to PC. |

When switching modes:
- The previous mode's HID devices send "release all" reports (no stuck buttons/keys)
- The look state (smoothing history, flick state) is reset

---

## Button Mapping (Controller Mode)

### v1 and v3

| Gamepad Button | Keyboard/Mouse Keys |
|----------------|---------------------|
| **A** (South) | Space, J |
| **B** (East) | LCtrl, RCtrl, K |
| **X** (West) | Q, H |
| **Y** (North) | E, U |
| **LB** | LShift, RShift |
| **RB** | R, I |
| **LT** (Left Trigger) | Mouse Left Click, LAlt |
| **RT** (Right Trigger) | Mouse Right Click, RAlt |
| **Back / Select** | Tab, Backspace |
| **Start / Menu** | Enter, Escape |
| **Left Stick Click** | C, X |
| **Right Stick Click** | V, Z |
| **Guide / Home** | Mouse Middle Click, G |
| **Aux 1** | F, T, Mouse Side Button |
| **Aux 2** | B, N, Mouse Extra Button |
| **Aux 3** | M, L |
| **Left Stick** | W (up), A (left), S (down), D (right) |
| **Right Stick** | Mouse movement |
| **D-pad** | Arrow keys, Numpad 2/4/6/8 |

> **Note:** v1 has a smaller button map (15 keys). v3 has the full expanded map shown above (35 keys, all 16 gamepad buttons used).

---

## Aim Pipeline Tuning

The response curve and smoothing constants are `#define`s at the top of `bridge.c`. Key values:

| Parameter | X | Y | Description |
|-----------|---|---|-------------|
| Sensitivity | 0.92 | 0.88 | Raw mouse delta multiplier |
| Deadzone | 0.75 | 0.75 | Mouse delta below this → zero output |
| Precision input | 9.0 | 9.0 | Upper bound of precision zone (mouse delta) |
| Turn input | 46.0 | 46.0 | Upper bound of turn zone (mouse delta) |
| Precision max | 34.0 | 30.0 | Max stick output in precision zone |
| Turn max | 94.0 | 90.0 | Max stick output in turn zone |
| Precision exponent | 1.55 | 1.55 | Curve shape in precision zone |
| Turn exponent | 1.13 | 1.13 | Curve shape in turn zone |
| Accel smoothing | 0.50 | 0.50 | How fast stick ramps up |
| Decel smoothing | 0.34 | 0.34 | How fast stick ramps down |
| Recenter | 0.77 | 0.77 | How fast stick returns to center |
| Y invert | — | true | Mouse down → stick up (natural for FPS) |

To change these values, edit the `#define`s in `bridge.c`, recompile, and redeploy.

---

## systemd Services

### v1

| Service | Type | Purpose |
|---------|------|---------|
| `stm32-hid-gamepad.service` | oneshot | Sets up the USB HID gadget (creates `/dev/hidg0`) |
| `stm32-mkb-bridge.service` | simple | Runs the bridge daemon |

### v3

| Service | Type | Purpose |
|---------|------|---------|
| `stm32-hid-gamepad-v3.service` | oneshot | Sets up 3 USB HID gadgets (creates `/dev/hidg0`, `/dev/hidg1`, `/dev/hidg2`) |
| `stm32-mkb-bridge-v3.service` | simple | Runs the bridge daemon |

The bridge service depends on the gadget service (`Requires=` + `After=`). Both are `WantedBy=multi-user.target` so they start on boot when enabled.

### Useful systemd commands

```bash
# Check status
systemctl status stm32-mkb-bridge-v3

# View logs
journalctl -u stm32-mkb-bridge-v3 --no-pager -n 20

# Restart
systemctl restart stm32-mkb-bridge-v3

# Stop
systemctl stop stm32-mkb-bridge-v3

# Disable auto-start
systemctl disable stm32-mkb-bridge-v3
```

---

## Debugging

### Live state

The bridge writes debug state to a temp file every 100ms:

```bash
# v1
watch -n 0.1 cat /tmp/stm32-mkb-state-c

# v3
watch -n 0.1 cat /tmp/stm32-mkb-state-v3
```

Output shows filtered deltas, flick state, look stick values, frame timing, and the raw HID report bytes.

### Check USB gadget status

```bash
# Is the UDC bound?
cat /sys/class/udc/49000000.usb-otg/state
# Should show: "configured" when cable is connected

# Do the HID devices exist?
ls -la /dev/hidg*

# Is the gadget set up?
ls /sys/kernel/config/usb_gadget/gamepad/
```

### Check input devices

```bash
# List detected input devices
cat /proc/bus/input/devices

# Check what the bridge found
journalctl -u stm32-mkb-bridge-v3 | grep -E "Mouse:|Keyboard:"
```

---

## Troubleshooting

| Problem | Solution |
|---------|----------|
| PC doesn't see a gamepad | Check USB-C cable is in the OTG port (CN7). Run `cat /sys/class/udc/49000000.usb-otg/state` — should say "configured". Try a different USB-C cable. |
| `/dev/hidg0` doesn't exist | Run `systemctl status stm32-hid-gamepad-v3` (or no `-v3` for v1). Check `ls /sys/class/udc/` shows `49000000.usb-otg`. |
| Bridge crashes on start | Check `journalctl -u stm32-mkb-bridge-v3 -n 20`. Ensure `/dev/hidg0` exists. Check `chmod +x` on the binary. |
| SCP upload fails | Stop the bridge service first — the running binary locks the file. `systemctl stop stm32-mkb-bridge-v3` then `scp`. |
| Mouse/keyboard not detected | Check they're plugged into the STM32's USB-A port, not the OTG port. Check `ls /dev/input/by-id/` on the STM32. |
| Caps Lock doesn't toggle (v3) | The keyboard must be detected by the bridge. Check `journalctl -u stm32-mkb-bridge-v3 \| grep Keyboard`. |
| Aim feels wrong | Edit the `#define` tuning constants in `bridge.c`, recompile, redeploy. |
| Board doesn't boot | Check the MicroSD card is properly flashed with OpenSTLinux. Try the serial console via ST-LINK (115200 baud). |
| Can't SSH to the board | Check ethernet cable. Try `ping <board-ip>`. Default IP may be DHCP — check your router's client list. You can also use serial console to find the IP (`ip addr`). |
| `docker` command fails | Make sure Docker Desktop is running. On Windows, check it in the system tray. |

---

## File Structure

```
stm32-mkb-gamepad/
├── README.md                          ← this file
├── v1/
│   ├── bridge.c                       ← C source (bridge daemon)
│   ├── Dockerfile                     ← cross-compile helper
│   ├── stm32-hid-gamepad.sh           ← USB gadget setup (1 HID: gamepad)
│   ├── stm32-hid-gamepad.service      ← systemd: gadget setup on boot
│   └── stm32-mkb-bridge.service       ← systemd: bridge daemon
└── v3/
    ├── bridge.c                       ← C source (bridge daemon + Caps Lock toggle)
    ├── Dockerfile                     ← cross-compile helper
    ├── stm32-hid-gamepad-v3.sh        ← USB gadget setup (3 HIDs: gamepad + kb + mouse)
    ├── stm32-hid-gamepad-v3.service   ← systemd: gadget setup on boot
    └── stm32-mkb-bridge-v3.service    ← systemd: bridge daemon
```

---

## License

**All Rights Reserved** for new original material owned by Derk Ottersberg.
See [LICENSE](LICENSE) and [licensing history](LICENSES/README.md) for prior-license and third-party exceptions.

Public source may be viewed and forked on GitHub. Issues and pull requests are welcome;
write access to this repository is reserved for the owner.

