# Native FreeBSD / GhostBSD Kernel Driver — Intelbras HD WCI720p (`1d6c:0103`)

A native FreeBSD/GhostBSD kernel module (`wci720p.ko`) for the **Intelbras HD WCI720p** USB webcam (`VID: 0x1d6c`, `PID: 0x0103`), built directly from the device's USB descriptors and Linux `uvcvideo` behavior.

Unlike `webcamd` (which runs Linux drivers in userland over `cuse(4)` and `libusb`), `wci720p.ko` talks directly to FreeBSD's native USB stack (`usb(4)` / `usbdi`) in kernel space and exposes a V4L2-compatible `/dev/videoN` character device.

---

## Hardware Architecture (`1d6c:0103`)

Extracted from the device's USB descriptors (`lsusb_1d6c_0103.txt`):

- **USB Specification**: USB 2.0 High-Speed (480 Mbps), Fullhan chipset
- **Interfaces 0 & 1 — Video (UVC 1.00, handled by `wci720p.ko`)**:
  - **Interface 0 (Video Control)**:
    - Terminal 1 (Camera Sensor): Auto-Exposure Mode, Exposure Time (Absolute)
    - Unit 2 (Processing Unit — includes 11-byte short descriptor quirk): Brightness, Contrast, Saturation, Sharpness, Gain, Power Line Frequency, White Balance Temperature, White Balance Automatic
    - Unit 3 (Extension Unit): Fullhan XU (`{a29e7641-de04-47e3-8b2b-f4341aff8888}`)
  - **Interface 1 (Video Streaming — EP `0x83` Isochronous IN, AltSettings 1–8)**:
    - Bandwidths from `128` to `3072` bytes/microframe (`1x128` up to `3x1024`)
    - Built-in retry logic for Fullhan `VS_PROBE_CONTROL` / `VS_COMMIT_CONTROL` initialization quirks
- **Interfaces 2 & 3 — Audio (UAC 1.00, handled by `snd_uaudio(4)`)**:
  - Mono 16-bit PCM microphone (8 kHz / 16 kHz, EP `0x85`).
  - `wci720p.ko` intentionally leaves interfaces 2 and 3 unclaimed so FreeBSD's built-in `snd_uaudio(4)` driver attaches automatically.

### Supported Video Formats & Frame Rates

| Format | Pixel Format (V4L2) | Resolutions & Frame Rates |
| --- | --- | --- |
| **Motion-JPEG** | `MJPG` (`V4L2_PIX_FMT_MJPEG`) | `640x360`, `640x480`, `800x600`, `1280x720` @ 30 / 25 / 15 fps |
| **YUYV 4:2:2** | `YUYV` (`V4L2_PIX_FMT_YUYV`) | `640x360`, `640x480` @ 30 / 25 / 15 fps; `800x600` @ 20 / 15 / 10 fps; `1280x720` @ 10 / 5 fps |
| **H.264** | `H264` (`V4L2_PIX_FMT_H264`) | `640x360`, `640x480`, `800x600`, `1280x720` @ 30 / 25 / 15 fps |

---

## Project Structure

| File | Description |
| --- | --- |
| `wci720p_main.c` | FreeBSD USB bus driver (`probe`, `attach`, `detach`, `USB_PNP_HOST_INFO`, `DRIVER_MODULE` for FreeBSD 13/14/15) |
| `wci720p_uvc.c` | UVC 1.00 engine: Probe/Commit negotiation, AltSetting selection, double-buffered Isochronous USB transfers, payload header parsing, and frame reassembly |
| `wci720p_v4l2.c` | Native V4L2 character device (`/dev/videoN`): `open`, `close`, `read`, `poll`, `mmap` (`contigmalloc`/`pmap_kextract`), and `VIDIOC_*` ioctls |
| `wci720p_v4l2_abi.h` | Self-contained 64-bit V4L2 ABI definitions matching `multimedia/v4l_compat` |
| `wci720p.h` | Internal softc, UVC constants, buffer queue structures, and prototypes |
| `Makefile` | Standard FreeBSD kernel module build file (`<bsd.kmod.mk>`) |
| `lsusb_1d6c_0103.txt` | Full USB descriptor dump captured from the hardware |

---

## Dependencies

### 1. Build Dependencies
Building a kernel module requires the BSD `make` (`bmake`), `clang`/`cc`, `lld` linker, base development headers, and the **kernel source tree** matching your running kernel in `/usr/src`:

- **On GhostBSD** (development tools and `make` are **not** installed by default):
  - **GhostBSD 25.x+ (PkgBase)**:
    ```sh
    sudo pkg update
    sudo pkg install -y GhostBSD-bmake GhostBSD-clang GhostBSD-lld GhostBSD-clibs-dev GhostBSD-src
    ```
    *(Alternatively, to install the full GhostBSD base development set: `sudo pkg install -y -g 'GhostBSD*-dev' GhostBSD-bmake GhostBSD-clang GhostBSD-lld GhostBSD-src`)*
  - **Older GhostBSD 24.x**:
    ```sh
    sudo pkg update
    sudo pkg install -y os-generic-userland-devtools bmake GhostBSD-src
    ```

- **On FreeBSD**:
  - Standard FreeBSD installations already include `make`, `cc` (`clang`), and `ld` in the base system. If `/usr/src/sys` is not present, install `src.txz` matching `uname -r`:
    ```sh
    # Example for FreeBSD 14.2-RELEASE (matches your running `uname -r`)
    fetch https://download.freebsd.org/releases/$(uname -m)/$(uname -r)/src.txz
    sudo tar -C / -xzf src.txz
    ```
  - If you use **FreeBSD PkgBase** without the development set installed:
    ```sh
    sudo pkg install -y FreeBSD-bmake FreeBSD-clang FreeBSD-lld FreeBSD-clibs-dev FreeBSD-src
    ```

Verify that all build tools and kernel sources are available before compiling:
```sh
which make cc ld
ls /usr/src/sys/conf/kmod.mk
```

### 2. Runtime & Testing Dependencies
No external kernel modules are required (`usb` is built into the GENERIC kernel). To inspect and test `/dev/video0` from userland, install:

```sh
sudo pkg install -y v4l-utils v4l_compat ffmpeg mpv
```

---

## Building

Copy this directory to your FreeBSD or GhostBSD machine and run:

```sh
cd Intelbras_HD_WCI720p
make
```

*(If you installed `bmake` from ports and `make` is not in `$PATH`, run `bmake` instead.)*

If your kernel sources are located in a non-default path, specify `SYSDIR`:

```sh
make SYSDIR=/path/to/src/sys
```

A successful build produces `wci720p.ko` in the current directory. To clean build artifacts:

```sh
make clean
```

---

## Loading & Testing (Before Installing)

### 1. Stop `webcamd` (if running)
If `webcamd` is active, stop it first so it does not claim the webcam's USB interface:

```sh
sudo service webcamd stop
```

### 2. Load the Kernel Module
```sh
sudo kldload ./wci720p.ko
```

Verify that the driver attached to the webcam and created `/dev/video0`:

```sh
dmesg | tail -n 15
ls -l /dev/video*
```

Expected `dmesg` output:
```text
wci720p0 on uhubX
wci720p0: <Intelbras HD WCI720p Intelbras HD WCI720p, class 239/2, rev 2.00/2.00, addr Y> on usbusZ
wci720p0: registered V4L2 device /dev/video0
wci720p0: Intelbras HD WCI720p (1d6c:0103) UVC 1.00 native driver ready
```

### 3. Grant Non-Root Access Safely (Dedicated `video` Group)
For security (least privilege), the driver creates `/dev/videoN` with `root:wheel` ownership and `0600` permissions by default. **Do not** add regular desktop users to the privileged `operator` group just for webcam access.

Instead, create a dedicated `video` group and configure `/etc/devfs.rules`:

```sh
# 1. Create a dedicated video group and add your user
sudo pw groupadd video
sudo pw groupmod video -m $USER

# 2. Add a devfs rule for /dev/video*
sudo tee -a /etc/devfs.rules <<'EOF'
[localrules=10]
add path 'video*' mode 0660 group video
EOF

# 3. Enable the ruleset and apply it
sudo sysrc devfs_system_ruleset="localrules"
sudo service devfs restart
```

Log out and back in for the new `video` group membership to take effect.

---

## Security Hardening

This driver implements the following kernel-level security mitigations:
- **Safe `mmap()` lifetime (`d_mmap_single` + `cdev_pager_allocate`)**: Frame buffers are backed by reference-counted descriptors (`wci720p_buf_mem`). Physical pages are never returned to `contigfree()` while mapped in userland, even across `VIDIOC_REQBUFS`, `close()`, or USB hot-unplug.
- **W^X & bounds enforcement**: `mmap()` rejects `VM_PROT_EXECUTE`, unaligned/negative offsets, and cross-buffer mappings.
- **Concurrency & hot-unplug safety**: A sleepable `sx(9)` lock serializes all control-path operations, and `destroy_dev()` drains active character device threads before USB transfers or buffers are torn down.
- **Exclusive streaming ownership**: Per-open `devfs_set_cdevpriv()` tracking prevents another process from hijacking or snooping an active video stream (`EBUSY`).
- **BadUSB & DoS hardening**: Validates the Video Streaming interface descriptor before attaching, checks exact USB control transfer lengths (`actlen`), uses overflow-safe buffer bounds arithmetic, and rate-limits kernel error logs (`ppsratecheck`).

---

## Installing Permanently

To install `wci720p.ko` into `/boot/modules` and update the kernel module linker hints (for automatic USB PnP loading):

```sh
sudo make install
sudo kldxref /boot/modules
```

To ensure the module loads automatically at boot, use **either**:

- `/etc/rc.conf` (recommended):
  ```sh
  sudo sysrc kld_list+="wci720p"
  ```
- **or** `/boot/loader.conf`:
  ```sh
  echo 'wci720p_load="YES"' | sudo tee -a /boot/loader.conf
  ```

To uninstall later:
```sh
sudo kldunload wci720p
sudo rm -f /boot/modules/wci720p.ko
sudo kldxref /boot/modules
```

---

## Testing the Webcam & Microphone

### 1. Query Capabilities, Formats, and Controls
```sh
v4l2-ctl -d /dev/video0 --all
v4l2-ctl -d /dev/video0 --list-formats-ext
v4l2-ctl -d /dev/video0 --list-ctrls
```

### 2. Adjust Camera Controls
```sh
v4l2-ctl -d /dev/video0 --set-ctrl=brightness=10
v4l2-ctl -d /dev/video0 --set-ctrl=contrast=40
v4l2-ctl -d /dev/video0 --set-ctrl=white_balance_automatic=1
```

### 3. Live Video Preview
Using **mpv**:
```sh
mpv av://v4l2:/dev/video0 --profile=low-latency --untimed
```

Using **ffplay** (MJPEG 720p @ 30fps):
```sh
ffplay -f v4l2 -input_format mjpeg -video_size 1280x720 -framerate 30 /dev/video0
```

Using **ffplay** (Uncompressed YUYV 640x480 @ 30fps):
```sh
ffplay -f v4l2 -input_format yuyv422 -video_size 640x480 -framerate 30 /dev/video0
```

### 4. Capture a Snapshot or Short Video Clip
```sh
# Capture a single JPEG frame
ffmpeg -f v4l2 -input_format mjpeg -video_size 1280x720 -i /dev/video0 -frames:v 1 snapshot.jpg

# Record a 5-second clip
ffmpeg -f v4l2 -input_format mjpeg -video_size 1280x720 -framerate 30 -i /dev/video0 -t 5 -c:v copy test.mkv
```

### 5. Verify the Built-in Microphone (`snd_uaudio`)
```sh
cat /dev/sndstat
```
You should see a `uaudio` PCM recording device listed alongside your system audio devices.

---

## Troubleshooting

- **`make: "/usr/share/mk/bsd.kmod.mk" line ...: Unable to locate the kernel source tree`**:
  Install the kernel sources into `/usr/src` (see [Build Dependencies](#1-build-dependencies)) or pass `SYSDIR=/path/to/src/sys`.
- **`kldload: can't load ./wci720p.ko: Exec format error` or ABI mismatch**:
  Ensure `/usr/src` matches the exact version of your running kernel (`uname -a`).
- **Device does not attach when plugged in**:
  Check `usbconfig list` to confirm `1d6c:0103` is detected, and verify `webcamd` is not already attached to it (`pgrep webcamd`). If already plugged in before `kldload`, unplug and replug the webcam or run `sudo usbconfig -d ugenX.Y reset`.
- **`Permission denied` opening `/dev/video0`**:
  Make sure your user is in the `video` group (`id`) and that `/etc/devfs.rules` is active (`ls -l /dev/video0`), or test temporarily with `sudo`.
- **Reloading after code changes**:
  ```sh
  sudo kldunload wci720p && make clean && make && sudo kldload ./wci720p.ko
  ```

---

## Fallback Alternative: Userland `webcamd`

If you prefer an out-of-the-box userland solution without compiling a kernel module, FreeBSD/GhostBSD ships `webcamd` (which wraps Linux's `uvcvideo` via `cuse(4)`):

```sh
sudo pkg install -y webcamd v4l_compat v4l-utils
sudo sysrc kld_list+="cuse"
sudo sysrc webcamd_enable="YES"
sudo pw groupmod webcamd -m $USER
sudo kldload cuse
sudo service webcamd start
```

---

## License

BSD 2-Clause License (`SPDX-License-Identifier: BSD-2-Clause`).
