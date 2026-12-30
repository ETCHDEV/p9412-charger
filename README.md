# P9412 wireless charging driver for Linux

Driver for the Renesas (IDT) P9412 wireless power receiver, as in the Google Pixel 8 and Pixel 8 Pro. The Pixel 7 Pro has the same chip.

**Not tested on a phone yet.** It compiles and its logic passed a simulation, no more. It charges a battery, so do not leave a phone alone with it. The device tree node is disabled on purpose.

## What it does
- Charges from a Qi pad with at most 700 mA and about 5 W, starting at 125 mA
- Stops at 80 °C chip temperature, at more than 14 V and after repeated over-current
- Loads the values that a pad needs to detect metal (FOD) from the device tree. Without them it allows at most 500 mA
- USB always wins over the pad

Not included: fast wireless charging, charging other devices, and anything that writes the memory of the chip.

## Files
| File | |
|---|---|
| `p9412_charger.c` | the driver, for `drivers/power/supply` |
| `p9412_charger_test.c` | KUnit tests |
| `idt,p9412.yaml` | device tree binding |
| `gs301-shusky-p9412.dtsi` | the pins of the Pixel 8 and 8 Pro |
| `patches/` | support for the wireless input in the MAX77759 charger, and what else has to change in the kernel |

**The FOD values are different for each phone model.** The ones in the patches are only for the Pixel 8. Never copy them to another phone, not even to the Pixel 8 Pro.

The driver was made for Linux 7.4 with the Tensor G3 support of [Trijal08/kernel-mainline](https://github.com/Trijal08/kernel-mainline).

## Credits
- Based on the P9412 driver by H0R1Z0N for the Pixel 7 Pro: [omamobile/linux-omamobile#442](https://github.com/omamobile/linux-omamobile/pull/442)
- Registers, limits and the order of the steps come from Google's [p9221_charger](https://android.googlesource.com/kernel/google-modules/bms/) driver
- Ideas for some of the protections come from [Rocho-EL-Locho/linux-gs101](https://github.com/Rocho-EL-Locho/linux-gs101)

## License
GPL-2.0-only. The binding is GPL-2.0-only OR BSD-2-Clause.
