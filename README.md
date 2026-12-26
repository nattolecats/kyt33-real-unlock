## KYT33 real unlock

Turns the "fake" bootloader unlock of the Qua tab QZ10 (KYT33) into a real one.

[kyt33-fake-unlock](https://github.com/nattolecats/kyt33-fake-unlock) only makes the bootloader
read a different lock flag. This tool changes the real lock state (stored in RPMB) to unlocked
and gives the `keymaster` partition its name back. The device then boots with VB 2.0 and
`verifiedbootstate=orange`.
It can also go back to the fake unlock.

> [!WARNING]
> This has been tested on a single KYT33 only. You do this at your own risk.
> If the partition gets its real name while RPMB still says locked, neither a custom Android nor
> a custom recovery boots, and only EDL is left. The tool checks for this before every write,
> but have a way to write the GPT over EDL ready before you start.

> [!IMPORTANT]
> **This does not work on a locked device.** The fake unlock has to be active first.
> See "How it works" for the reason.
> **It does not work with the stock ROM either**, which hangs at boot with the fake unlock.
> You have to build LineageOS with the software keymaster first.

### The steps

The real unlock is only possible because the device was started with the fake unlock. That is why
it takes this way round:

1. Dump your own stock `boot`, `recovery` and `system`. You need them to go back to stock.
2. Do the fake unlock with [kyt33-fake-unlock](https://github.com/nattolecats/kyt33-fake-unlock).
3. Build LineageOS 18.1 with the software keymaster and gatekeeper, flash it and format data
   (next section).
4. Build the tool (see "Build").
5. From that LineageOS, check the state and do the real unlock.

### Build LineageOS with the software keymaster

The TrustZone keymaster and gatekeeper do not work with the fake unlock, and the stock ROM hangs
at boot without them. So the LineageOS you build **must use the software ones**. These are the
changes in the device tree:

1. Keymaster. AOSP 11 has no `keystore.default` module, and without one `keystore.msm8953` is
   taken, also when the property below is set. Copy `keymaster/` of this repository into
   the device tree. It is a small `keystore.default` module around the AOSP software keymaster.
   Then, in `device.mk`, add it to the keymaster packages, and props:
   ```
   PRODUCT_PACKAGES += \
       android.hardware.keymaster@3.0-impl \
       android.hardware.keymaster@3.0-service \
       keystore.default

   PRODUCT_PROPERTY_OVERRIDES += \
       ro.hardware.keystore=default
   ```
2. Gatekeeper. In `device.mk`, replace `android.hardware.gatekeeper@1.0-impl` and
   `android.hardware.gatekeeper@1.0-service` with the software service:
   ```
   PRODUCT_PACKAGES += \
       android.hardware.gatekeeper@1.0-service.software
   ```
   and remove the `android.hardware.gatekeeper` entry from `manifest.xml`. The software service
   declares itself.

### Files

| File | What it is |
|---|---|
| `kyt33-real-unlock.c` | Source of the tool, a 64-bit Android program (Android 7.0 or later) |
| `Makefile`, `drop-pie-flag.py` | Build it, see "Build" |
| `keymaster/` | Software keymaster module for the LineageOS device tree |

### Requirements

- A KYT33 with the fake unlock, installed LineageOS 18.1 (or some custom roms), and booted into **normal Android**. It does not work from recovery.
- Rooted debugging (`adb root` on LineageOS).
- `qseecomd` running. LineageOS starts it by itself.
- Battery at 30 % or more.

### Before you start: check

The repository does not hold a built program, so build `kyt33-real-unlock` first (see "Build").

```
adb root
adb shell mkdir -p /data/local/tmp/kyt33-real-unlock
adb push kyt33-real-unlock /data/local/tmp/kyt33-real-unlock/
adb shell chmod 755 /data/local/tmp/kyt33-real-unlock/kyt33-real-unlock
adb shell /data/local/tmp/kyt33-real-unlock/kyt33-real-unlock --status
```

`--status` changes nothing. With the fake unlock it must print:

```
bootloader: known commands
running with:   the FAKE unlock
partition name: keymastex
RPMB state:     locked
devinfo state:  unlocked
next start:     FAKE unlock
```

If it prints `STOP`, do not continue.

### How to do real unlock

1. Run it.
   ```
   adb shell /data/local/tmp/kyt33-real-unlock/kyt33-real-unlock --unlock
   ```
   It makes a backup, writes RPMB, reads it back, and only then renames the partition.
   It must end with `DONE`.
2. Copy the backup folder it shows (`kyt33-backup-<number>`) to your PC with `adb pull`.
   Keep it private: it comes from your own device.
3. Reboot and check.
   ```
   adb reboot
   adb shell getprop ro.boot.verifiedbootstate
   ```
   It must print `orange`.

> [!NOTE]
> `devinfo` keeps the unlocked flags. VB 2.0 does not read them, and `--relock` needs them,
> so leave them as they are.

### How to go back to the fake unlock

This takes two runs, with a reboot between them.

> [!IMPORTANT]
> After the first run the device is at the fake unlock again. Have the LineageOS with the software
> keymaster installed before you start. A ROM which needs the QCOM keymaster, the stock ROM
> included, hangs there, and you cannot do the second run.

1. Rename the partition. It must end with `HALF DONE`.
   ```
   adb shell /data/local/tmp/kyt33-real-unlock/kyt33-real-unlock --relock
   adb reboot
   ```
2. Set RPMB to locked. It must end with `DONE`.
   ```
   adb shell /data/local/tmp/kyt33-real-unlock/kyt33-real-unlock --relock
   ```

> [!NOTE]
> If you set the flags in `devinfo` to 0 after the real unlock, the first run stops, because
> `aboot` write-protects `devinfo` while Android runs. Do the first run in a custom recovery
> with a root shell instead, and the second run in LineageOS.

After this, do not write the stock GPT back while a custom `boot` or `recovery` is installed.
To return to stock, follow the steps in kyt33-fake-unlock.

### Limitations

- The bootloader state cannot be shown by the tool after a real unlock, because RPMB is closed
  by then. It uses what the bootloader reports to Android instead.
- The tool has only been run on LineageOS 18.1 (3.18 kernel). It cannot be used from the stock
  ROM, which hangs at boot with the fake unlock.
- Android 7.x has not been tried on a device. It was only checked that the program starts with
  the linker and libc of Android 7.0 (under QEMU), which says nothing about the steps after that.
  It is also not tested whether LineageOS 18.1 boots on a device with the 7.x firmware.
- Other models are refused.

### Build

You need a Linux PC with `make`, `python3` and the Android NDK. Tested with NDK r26d
(26.3.11579264) and r28c (28.2.13676358).

1. Get the NDK, in one of these ways:
   - `sdkmanager "ndk;28.2.13676358"`, which installs it below `~/Android/Sdk/ndk/`.
   - Download it from <https://developer.android.com/ndk/downloads> and unpack it anywhere.
2. Build in this folder. This makes `kyt33-real-unlock`.
   ```
   make
   ```
   To choose the NDK:
   ```
   make NDK=/path/to/android-ndk-r26d
   ```
   Without `NDK=` it takes `$ANDROID_NDK_HOME`, else `$ANDROID_NDK_ROOT`, else the newest one
   in `~/Android/Sdk/ndk/`. On another kind of PC, also set `HOST=` to the folder name in
   `toolchains/llvm/prebuilt/` of the NDK.
3. Check the result.
   ```
   readelf -d kyt33-real-unlock | grep FLAGS_1
   ```
   It must say `NOW` and not `PIE`.

The `Makefile` does two things:

- It compiles for API 24 (Android 7.0). The NDK then stops the build if the code uses something
  which only a newer Android has.
- It clears the `DF_1_PIE` flag (`drop-pie-flag.py`). The NDK's linker sets it, and Android 7.x
  would print `unsupported flags DT_FLAGS_1` at every start.

### How it works

- `aboot` decides the Verified Boot version from the partition table only.
  If a partition named `keymaster` exists it uses VB 2.0, if not it uses VB 1.0.
- With VB 2.0, the lock state comes from RPMB, through the Keymaster trusted app.
  Before `aboot` starts the kernel, it sends the Keymaster "milestone" (command `0x204`).
  After that the app does not accept changes of the lock state any more.
  This is why a locked device cannot be unlocked from Android, even with root.
- With VB 1.0, the lock state in RPMB is not protected. `aboot` does not load the Keymaster app
  and does not send the milestone, so nobody closes the lock state before Android starts.
  `qseecomd` does not protect it either: it only passes the RPMB requests of trusted apps on
  to the eMMC.
- So with the fake unlock, root can load the signed Keymaster app of the device itself and use
  the same commands as `aboot`: `0x202` reads the lock state and `0x203` writes it.
  The app signs the RPMB write inside TrustZone. The RPMB key is never read or changed.
- The data is the same 4096-byte structure as in `devinfo`: `is_unlocked` is at `0x10`,
  `is_unlock_critical` is at `0x18`. Only these two flags are changed.
- Before it does anything, the tool looks for both command numbers in the `aboot` of the device
  and stops if they are different.
- In recovery, TrustZone refuses to load the common library (`cmnlib`), so the Keymaster app
  cannot be started there, even with `qseecomd` running. The reason is not known.
- The order of the writes matters. After every single write, the next boot must still be
  unlocked, also if the power fails at that moment:

  | | 1st | 2nd |
  |---|---|---|
  | `--unlock` | RPMB to unlocked | `keymastex` to `keymaster` |
  | `--relock` | `keymaster` to `keymastex` | RPMB to locked |

- The KYT33 has no backup GPT, so the GPT header and the entry are written in one request and
  read back.
