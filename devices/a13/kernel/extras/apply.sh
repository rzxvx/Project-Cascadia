#!/bin/sh
# Add our kernel files to the tree (cwd = kernel source root, /extras = this dir).
set -eu
cp /extras/apple_fb_earlycon.c drivers/tty/serial/apple_fb_earlycon.c
if ! grep -q apple_fb_earlycon drivers/tty/serial/Makefile; then
    printf 'obj-$(CONFIG_SERIAL_EARLYCON) += apple_fb_earlycon.o\n' \
        >> drivers/tty/serial/Makefile
fi
# Touch bring-up: the "spi-1,samsung" SPI controller, raw SMC keys in debugfs
cp /extras/spi-apple-s5l.c drivers/spi/spi-apple-s5l.c
if ! grep -q spi-apple-s5l drivers/spi/Makefile; then
    printf 'obj-$(CONFIG_SPI_MASTER) += spi-apple-s5l.o\n' >> drivers/spi/Makefile
fi
cp /extras/apple_smc_keys.c drivers/mfd/apple_smc_keys.c
if ! grep -q apple_smc_keys drivers/mfd/Makefile; then
    printf 'obj-$(CONFIG_MFD_MACSMC) += apple_smc_keys.o\n' >> drivers/mfd/Makefile
fi
# The touchscreen (HBPP firmware load + HID-over-SPI)
cp /extras/apple_hidspi_touch.c drivers/input/touchscreen/apple_hidspi_touch.c
if ! grep -q apple_hidspi_touch drivers/input/touchscreen/Makefile; then
    printf 'obj-$(CONFIG_SPI_MASTER) += apple_hidspi_touch.o\n' >> drivers/input/touchscreen/Makefile
fi
# iPad 9 (BOARD=j181): its device tree (/dts), the iPad's framebuffer in the earlycon, the Z2 touch
# driver (the A12 iPad 8's) with its 24 MHz reference clock, SPI mode 3
if [ "${BOARD:-n104}" = j181 ]; then
    cp /dts/t8030-j181.dts arch/arm64/boot/dts/apple/t8030-j181.dts
    if ! grep -q t8030-j181 arch/arm64/boot/dts/apple/Makefile; then
        sed -i 's/^dtb-\$(CONFIG_ARCH_APPLE) += t8030-n104.dtb$/&\ndtb-$(CONFIG_ARCH_APPLE) += t8030-j181.dtb/' \
            arch/arm64/boot/dts/apple/Makefile
    fi
    grep -q t8030-j181 arch/arm64/boot/dts/apple/Makefile
    # apple_fb_earlycon.c hard-codes the iPhone 11 framebuffer; the iPad's (from m1n1's log):
    # 0x8bac98000, stride 0x1980, 1620x2160, no notch. The iPhone's address is past the end
    # of the iPad's 3 GB of RAM, so the first console write would fault.
    F=drivers/tty/serial/apple_fb_earlycon.c
    sed -i -e 's/^#define FB_PHYS.*/#define FB_PHYS\t\t0x8bac98000UL/' \
           -e 's/^#define FB_STRIDE.*/#define FB_STRIDE\t0x1980/' \
           -e 's/^#define FB_WIDTH.*/#define FB_WIDTH\t1620/' \
           -e 's/^#define FB_HEIGHT.*/#define FB_HEIGHT\t2160/' \
           -e 's/^#define TOP_ROW.*/#define TOP_ROW\t\t32/' \
           -e 's/^#define BOTTOM_ROW.*/#define BOTTOM_ROW\t2128/' "$F"
    grep -q 'FB_PHYS.*0x8bac98000UL' "$F"
    cp /extras/apple_z2_j171.c drivers/input/touchscreen/apple_z2_j171.c
    if ! grep -q apple_z2_j171 drivers/input/touchscreen/Makefile; then
        printf 'obj-$(CONFIG_SPI_MASTER) += apple_z2_j171.o\n' >> drivers/input/touchscreen/Makefile
    fi
    cp /extras/clk-apple-t8020-touch.c drivers/clk/clk-apple-t8020-touch.c
    if ! grep -q clk-apple-t8020-touch drivers/clk/Makefile; then
        printf 'obj-$(CONFIG_COMMON_CLK) += clk-apple-t8020-touch.o\n' >> drivers/clk/Makefile
    fi
    # the Z2 driver sets SPI mode 3; the PIO SPI controller must accept it
    sed -i 's/^\tctlr->use_gpio_descriptors = true;$/&\n\tctlr->mode_bits = SPI_CPOL | SPI_CPHA;/' drivers/spi/spi-apple-s5l.c
    grep -q 'ctlr->mode_bits = SPI_CPOL' drivers/spi/spi-apple-s5l.c
fi
echo "extras applied"
