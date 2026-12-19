// SPDX-License-Identifier: GPL-2.0-only
/*
 * TI OMAP1 McBSP SPI Master driver (Clock-Stop Mode)
 * Drives the Nokia 770 onboard STLC4370 / CX3110x Wi-Fi chip on McBSP2.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>

/* OMAP16xx McBSP 16-bit registers (2-byte stride) */
#define MCBSP_DRR2	0x00
#define MCBSP_DRR1	0x02
#define MCBSP_DXR2	0x04
#define MCBSP_DXR1	0x06
#define MCBSP_SPCR2	0x08
#define MCBSP_SPCR1	0x0a
#define MCBSP_RCR2	0x0c
#define MCBSP_RCR1	0x0e
#define MCBSP_XCR2	0x10
#define MCBSP_XCR1	0x12
#define MCBSP_SRGR2	0x14
#define MCBSP_SRGR1	0x16
#define MCBSP_PCR0	0x24

#define SPCR1_RRST	BIT(0)
#define SPCR1_RRDY	BIT(1)
#define SPCR1_CLKSTP	(3 << 11)

#define SPCR2_XRST	BIT(0)
#define SPCR2_XRDY	BIT(1)
#define SPCR2_GRST	BIT(6)
#define SPCR2_FRST	BIT(7)

#define PCR0_FSXP	BIT(3)
#define PCR0_CLKXM	BIT(9)
#define PCR0_FSXM	BIT(11)

#define SRGR2_CLKSM	BIT(13)

struct omap1_mcbsp_spi {
	void __iomem *base;
	struct clk *clk;
	struct gpio_desc *cs_gpio;
	struct device *dev;
};

static inline u16 mcbsp_rd(struct omap1_mcbsp_spi *m, u32 reg)
{
	return readw_relaxed(m->base + reg);
}

static inline void mcbsp_wr(struct omap1_mcbsp_spi *m, u32 reg, u16 val)
{
	writew_relaxed(val, m->base + reg);
}

static void omap1_mcbsp_spi_hw_init(struct omap1_mcbsp_spi *m)
{
	unsigned long rate = clk_get_rate(m->clk);
	unsigned int div = 6;

	if (rate) {
		/* Keep SPI clock <= 10 MHz (min div 6 proven glitch-free on Nokia 770) */
		div = DIV_ROUND_UP(rate, 10000000UL);
		if (div < 6)
			div = 6;
		if (div > 128)
			div = 128;
	}

	mcbsp_wr(m, MCBSP_SPCR2, 0x0000);
	mcbsp_wr(m, MCBSP_SPCR1, 0x0000);
	udelay(100);

	/* 16-bit single-phase words, 1-bit data delay */
	mcbsp_wr(m, MCBSP_RCR1, 2 << 5);
	mcbsp_wr(m, MCBSP_XCR1, 2 << 5);
	mcbsp_wr(m, MCBSP_RCR2, 0x0001);
	mcbsp_wr(m, MCBSP_XCR2, 0x0001);

	/* Sample Rate Generator driven by internal armper_ck */
	mcbsp_wr(m, MCBSP_SRGR2, SRGR2_CLKSM);
	mcbsp_wr(m, MCBSP_SRGR1, (div - 1) & 0x7f);

	/* SPI Master: CLKX/FSX outputs, FSX active-low, TX rising, RX falling */
	mcbsp_wr(m, MCBSP_PCR0, PCR0_FSXM | PCR0_CLKXM | PCR0_FSXP);

	/* Clock-stop mode with half-cycle delay */
	mcbsp_wr(m, MCBSP_SPCR1, SPCR1_CLKSTP);

	/* Bring up SRG -> TX/RX -> Frame Sync */
	mcbsp_wr(m, MCBSP_SPCR2, SPCR2_GRST);
	udelay(100);
	mcbsp_wr(m, MCBSP_SPCR2, SPCR2_GRST | SPCR2_XRST);
	mcbsp_wr(m, MCBSP_SPCR1, SPCR1_CLKSTP | SPCR1_RRST);
	udelay(500);
	mcbsp_wr(m, MCBSP_SPCR2, SPCR2_GRST | SPCR2_XRST | SPCR2_FRST);
	udelay(100);

	dev_info(m->dev, "OMAP1 McBSP2 SPI master ready (clk=%lu Hz, div=%u)\n",
		 rate, div);
}

static int omap1_mcbsp_spi_xfer16(struct omap1_mcbsp_spi *m, u16 tx, u16 *rx)
{
	int tries = 5000;
	u16 v;

	while (!(mcbsp_rd(m, MCBSP_SPCR2) & SPCR2_XRDY)) {
		if (--tries == 0) {
			mcbsp_wr(m, MCBSP_SPCR2, SPCR2_GRST | SPCR2_FRST);
			udelay(10);
			mcbsp_wr(m, MCBSP_SPCR2,
				 SPCR2_GRST | SPCR2_XRST | SPCR2_FRST);
			udelay(10);
			dev_err_ratelimited(m->dev, "McBSP2 TX XRDY timeout\n");
			return -EIO;
		}
	}

	mcbsp_wr(m, MCBSP_DXR1, tx);

	tries = 5000;
	while (!(mcbsp_rd(m, MCBSP_SPCR1) & SPCR1_RRDY)) {
		if (--tries == 0) {
			mcbsp_wr(m, MCBSP_SPCR1, SPCR1_CLKSTP);
			udelay(10);
			mcbsp_wr(m, MCBSP_SPCR1, SPCR1_CLKSTP | SPCR1_RRST);
			udelay(10);
			dev_err_ratelimited(m->dev, "McBSP2 RX RRDY timeout\n");
			return -EIO;
		}
	}

	v = mcbsp_rd(m, MCBSP_DRR1);
	if (rx)
		*rx = v;

	return 0;
}

static int omap1_mcbsp_spi_transfer_one_message(struct spi_controller *ctlr,
						struct spi_message *msg)
{
	struct omap1_mcbsp_spi *m = spi_controller_get_devdata(ctlr);
	struct spi_transfer *t;
	int status = 0;

	/* Assert CS (active-low GPIO -> logical 1 = physical LOW) */
	gpiod_set_value(m->cs_gpio, 1);

	list_for_each_entry(t, &msg->transfers, transfer_list) {
		const u8 *tx_buf = t->tx_buf;
		u8 *rx_buf = t->rx_buf;
		size_t words = t->len >> 1;
		size_t i;

		if (t->len == 0)
			continue;

		for (i = 0; i < words; i++) {
			u16 tx = tx_buf ? get_unaligned_le16(tx_buf + i * 2) : 0;
			u16 rx = 0;

			status = omap1_mcbsp_spi_xfer16(m, tx, &rx);
			if (status)
				goto out;
			if (rx_buf)
				put_unaligned_le16(rx, rx_buf + i * 2);
		}

		if (t->len & 1) {
			u16 tx = tx_buf ? tx_buf[t->len - 1] : 0;
			u16 rx = 0;

			status = omap1_mcbsp_spi_xfer16(m, tx, &rx);
			if (status)
				goto out;
			if (rx_buf)
				rx_buf[t->len - 1] = rx & 0xff;
		}

		msg->actual_length += t->len;

		if (t->cs_change && !list_is_last(&t->transfer_list,
						  &msg->transfers)) {
			gpiod_set_value(m->cs_gpio, 0);
			udelay(1);
			gpiod_set_value(m->cs_gpio, 1);
		}
	}

out:
	/* Deassert CS (logical 0 = physical HIGH) */
	gpiod_set_value(m->cs_gpio, 0);
	msg->status = status;
	spi_finalize_current_message(ctlr);
	return 0;
}

static int omap1_mcbsp_spi_probe(struct platform_device *pdev)
{
	struct spi_controller *ctlr;
	struct omap1_mcbsp_spi *m;
	int ret;

	ctlr = devm_spi_alloc_host(&pdev->dev, sizeof(*m));
	if (!ctlr)
		return -ENOMEM;

	m = spi_controller_get_devdata(ctlr);
	m->dev = &pdev->dev;

	m->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(m->base))
		return PTR_ERR(m->base);

	m->cs_gpio = devm_gpiod_get(&pdev->dev, "cs", GPIOD_OUT_LOW);
	if (IS_ERR(m->cs_gpio))
		return dev_err_probe(&pdev->dev, PTR_ERR(m->cs_gpio),
				     "failed to get CS GPIO\n");

	m->clk = devm_clk_get_enabled(&pdev->dev, "armper_ck");
	if (IS_ERR(m->clk))
		return dev_err_probe(&pdev->dev, PTR_ERR(m->clk),
				     "failed to get armper_ck\n");

	omap1_mcbsp_spi_hw_init(m);

	ctlr->bus_num = 1;
	ctlr->num_chipselect = 1;
	ctlr->bits_per_word_mask = SPI_BPW_MASK(16);
	ctlr->mode_bits = SPI_MODE_0 | SPI_MODE_1;
	ctlr->transfer_one_message = omap1_mcbsp_spi_transfer_one_message;

	ret = devm_spi_register_controller(&pdev->dev, ctlr);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to register SPI controller\n");

	return 0;
}

static struct platform_driver omap1_mcbsp_spi_driver = {
	.driver = {
		.name = "omap1-mcbsp-spi",
	},
	.probe = omap1_mcbsp_spi_probe,
};
module_platform_driver(omap1_mcbsp_spi_driver);

MODULE_DESCRIPTION("OMAP1 McBSP2 SPI Master Driver (Nokia 770 WLAN)");
MODULE_LICENSE("GPL");
