# P9412 wireless charging driver for Linux

Driver for the Renesas (IDT) P9412 wireless power receiver, as in the Google Pixel 8 and Pixel 8 Pro. The Pixel 7 Pro has the same chip.

**It works on a Pixel 8.** Tested on one phone with one Qi pad: up to 10 W, about 1.9 A into the battery, for more than 5 minutes without a fault, and with many lifts. The Pixel 8 Pro and the Pixel 7 Pro were not tested. It charges a battery, so watch a new phone or pad for a while.

## What it does
- Charges from a Qi pad with up to 1 A and 10 W if the pad offers at least 10 W, otherwise with up to 700 mA and 5 W
- Starts at 125 mA, stays at 500 mA for 30 seconds and then goes up step by step, as long as the voltage of the pad holds. If it falls, the driver goes one step back and stays there. So a phone that is not well placed charges slower instead of stopping again and again
- A short lift does not cost any speed. A pad that cannot even give the first step is left alone for a minute
- Less current from 65 °C chip temperature, a stop at 80 °C, at more than 14 V and after repeated over-current
- Loads the values that a pad needs to detect metal (FOD) from the device tree. Without them it allows at most 500 mA
- USB always wins over the pad

A stand made for phones with magnets needs care: without them each placement is different. On the test stand 1 A, 800 mA, 600 mA or almost nothing was possible, depending on how the phone sat.

Not included: fast wireless charging, charging other devices, and anything that writes the memory of the chip.

## Files
| File | |
|---|---|
| `p9412_charger.c` | the driver, for `drivers/power/supply` |
| `p9412_charger_test.c` | KUnit tests |
| `idt,p9412.yaml` | device tree binding |
| `gs301-shusky-p9412.dtsi` | the pins of the Pixel 8 and 8 Pro |
| `patches/` | support for the wireless input in the MAX77759 charger with its fixes, and what else has to change in the kernel |

**The FOD values are different for each phone model.** The ones in the patches are only for the Pixel 8. Never copy them to another phone, not even to the Pixel 8 Pro.

The driver was made for Linux 7.4 with the Tensor G3 support of [Trijal08/kernel-mainline](https://github.com/Trijal08/kernel-mainline).

## Credits
- Based on the P9412 driver by H0R1Z0N for the Pixel 7 Pro: [omamobile/linux-omamobile#442](https://github.com/omamobile/linux-omamobile/pull/442)
- Registers, limits and the order of the steps come from Google's [p9221_charger](https://android.googlesource.com/kernel/google-modules/bms/) driver
- Ideas for some of the protections come from [Rocho-EL-Locho/linux-gs101](https://github.com/Rocho-EL-Locho/linux-gs101)

## License
GPL-2.0-only. The binding is GPL-2.0-only OR BSD-2-Clause.

Made with AI assistance (Claude Opus 5.6) and tested on a Pixel 8.
