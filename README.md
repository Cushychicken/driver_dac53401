# TI DAC53401 IIO Driver (out-of-tree)

## What it is
Linux I²C driver for **TI DAC53401** (and DAC43401) exposing an **IIO** DAC interface:
- `out_voltage0_raw` — N-bit code write/read (10-bit by default).
- `out_voltage0_scale` — reports volts/LSB based on selected reference.
- `out_voltage0_powerdown` — `0` normal, `1` 10k-to-GND.
- `nvm_program` (write-only, optional) — write `1` to persist current configuration to device NVM. **Use sparingly**.

Registers/behavior per TI datasheet: DAC_DATA at `0x10` (bits `[11:2]`), `GENERAL_CONFIG` at `0xD1` with `REF_EN`, `DAC_SPAN` and `DAC_PDN`, `TRIGGER` at `0xD3` with `NVM_PROG`, etc.

## Build (locally)
```bash
make
sudo insmod dac53401.ko
# or
sudo modprobe i2c-dev
```

## Build with Buildroot
Use a `package/yourmodule/yourmodule.mk` like:
```make
YOURMODULE_VERSION = 1.0
YOURMODULE_SITE = $(TOPDIR)/../external/dac53401   # path to this source
YOURMODULE_SITE_METHOD = local
YOURMODULE_LICENSE = GPL-2.0
YOURMODULE_DEPENDENCIES = linux
YOURMODULE_MODULE_SUBDIRS = .  # builds this directory as a kernel module
$(eval $(kernel-module))
$(eval $(generic-package))
```
This Makefile already conforms to `kernel-module.mk` expectations (Kbuild `obj-m += ...`).

## Device Tree example
```dts
&i2c1 {
    status = "okay";

    dac@48 {
        compatible = "ti,dac53401";
        reg = <0x48>;                 // A0 pin sets address
        // Choose internal 1.21V reference with 2x, 3x, or 4x span (1.5x default if omitted)
        ti,use-internal-ref;
        ti,intref-gain-x100 = <200>;  // 150, 200, 300, or 400 => 1.5x, 2x, 3x, 4x
        // If using VDD as reference, optionally provide supply for SCALE reporting:
        ti,vdd-supply-uv = <3300000>; // µV, used to compute out_voltage0_scale
        // For DAC43401 (8-bit), alternatively:
        // ti,resolution-bits = <8>;
    };
};
```

## Userspace (sysfs) endpoints
IIO classic sysfs (assuming device index 0):
```
/sys/bus/iio/devices/iio:device0/out_voltage0_raw
/sys/bus/iio/devices/iio:device0/out_voltage0_scale
/sys/bus/iio/devices/iio:device0/out_voltage0_powerdown
/sys/bus/iio/devices/iio:device0/nvm_program
```

### Examples
Set output to mid-scale (10-bit => 512):
```bash
echo 512 | sudo tee /sys/bus/iio/devices/iio:device0/out_voltage0_raw
```

Use internal ref ×2 gain at 10-bit => scale ≈ `1.21*2 / (2^10-1)` V/LSB:
```bash
cat /sys/bus/iio/devices/iio:device0/out_voltage0_scale
```

Power down to 10k-GND:
```bash
echo 1 | sudo tee /sys/bus/iio/devices/iio:device0/out_voltage0_powerdown
```

Persist current config to NVM (consumes endurance):
```bash
echo 1 | sudo tee /sys/bus/iio/devices/iio:device0/nvm_program
```

## Notes / Caveats
- **Endian**: regmap is configured **big-endian** for 16-bit values, which matches typical TI register framing; adjust if your silicon expects the opposite on the wire.
- **Scale with VDD**: if `ti,use-internal-ref` is not set, the driver assumes VDD as reference and uses `ti,vdd-supply-uv` (if provided) to report `out_voltage0_scale`. Without it, `scale` returns `0/1` (unknown).
- **NVM endurance**: datasheet lists finite cycles; don’t spam `nvm_program`.
