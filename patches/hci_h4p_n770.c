// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nokia 770 (OMAP1710) TI BRF6150 Bluetooth HCI H4+ Driver for Linux 6.12
 *
 * Based on Nokia's hci_h4p driver (Copyright (C) 2005-2006 Nokia Corporation,
 * Ville Tervo <ville.tervo@nokia.com>), modernized for Linux 6.12 gpiod,
 * timer_setup, tasklet_setup, and BlueZ 5 HCI core APIs.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/spinlock.h>
#include <linux/serial_reg.h>
#include <linux/skbuff.h>
#include <linux/timer.h>
#include <linux/interrupt.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/platform_data/hci_h4p_n770.h>

#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>
#include <net/bluetooth/hci.h>

#define UART_SYSC_OMAP_RESET	0x03
#define UART_SYSS_RESETDONE	0x01
#define UART_OMAP_SSR_TXFULL	0x01

#define MAX_BAUD_RATE		921600
#define UART_CLOCK		48000000
#define INIT_SPEED		120000
#define PM_TIMEOUT		200

/* H4+ packet types */
#define H4_CMD_PKT		0x01
#define H4_ACL_PKT		0x02
#define H4_SCO_PKT		0x03
#define H4_EVT_PKT		0x04
#define H4_NEG_PKT		0x06
#define H4_ALIVE_PKT		0x07

/* RX states */
#define WAIT_FOR_PKT_TYPE	1
#define WAIT_FOR_HEADER		2
#define WAIT_FOR_DATA		3

struct hci_fw_event {
	struct hci_event_hdr hev;
	struct hci_ev_cmd_complete cmd;
	u8 status;
} __packed;

struct hci_h4p_info {
	struct hci_dev *hdev;
	struct device *dev;
	spinlock_t lock;

	void __iomem *uart_base;
	int irq;
	int wake_irq;

	struct gpio_desc *reset_gpio;
	struct gpio_desc *bt_wakeup_gpio;
	struct gpio_desc *host_wakeup_gpio;

	u8 chip_type;
	u8 bt_sysclk;
	u8 bdaddr[6];

	bool running;
	struct sk_buff *alive_cmd_skb;
	struct completion init_completion;
	struct completion fw_completion;
	int fw_error;
	int init_error;

	struct sk_buff_head txq;
	struct tasklet_struct tx_task;

	struct sk_buff *rx_skb;
	long rx_count;
	unsigned long rx_state;
	unsigned long garbage_bytes;
	struct tasklet_struct rx_task;

	int pm_enabled;
	int tx_pm_enabled;
	int rx_pm_enabled;
	struct timer_list tx_pm_timer;
	struct timer_list rx_pm_timer;

	int tx_clocks_en;
	int rx_clocks_en;
	spinlock_t clocks_lock;
	struct clk *uart_fclk;
};

/* ---------------- Low-level OMAP UART helpers ---------------- */

static inline void hci_h4p_outb(struct hci_h4p_info *info, unsigned int offset, u8 val)
{
	__raw_writeb(val, info->uart_base + (offset << 2));
}

static inline u8 hci_h4p_inb(struct hci_h4p_info *info, unsigned int offset)
{
	return __raw_readb(info->uart_base + (offset << 2));
}

static void hci_h4p_set_rts(struct hci_h4p_info *info, int active)
{
	u8 b = hci_h4p_inb(info, UART_MCR);

	if (active)
		b |= UART_MCR_RTS;
	else
		b &= ~UART_MCR_RTS;
	hci_h4p_outb(info, UART_MCR, b);
}

static int hci_h4p_wait_for_cts(struct hci_h4p_info *info, int active, int timeout_ms)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(timeout_ms);

	for (;;) {
		int state = hci_h4p_inb(info, UART_MSR) & UART_MSR_CTS;

		if (active ? (state != 0) : (state == 0))
			return 0;
		if (time_after(jiffies, timeout))
			return -ETIMEDOUT;
		cpu_relax();
	}
}

static void __hci_h4p_set_auto_ctsrts(struct hci_h4p_info *info, int on, u8 which)
{
	u8 lcr, b;

	lcr = hci_h4p_inb(info, UART_LCR);
	hci_h4p_outb(info, UART_LCR, 0xbf);
	b = hci_h4p_inb(info, UART_EFR);
	if (on)
		b |= which;
	else
		b &= ~which;
	hci_h4p_outb(info, UART_EFR, b);
	hci_h4p_outb(info, UART_LCR, lcr);
}

static void hci_h4p_set_auto_ctsrts(struct hci_h4p_info *info, int on, u8 which)
{
	unsigned long flags;

	spin_lock_irqsave(&info->lock, flags);
	__hci_h4p_set_auto_ctsrts(info, on, which);
	spin_unlock_irqrestore(&info->lock, flags);
}

static void hci_h4p_change_speed(struct hci_h4p_info *info, unsigned long speed)
{
	unsigned int divisor;
	u8 lcr, mdr1;

	if (speed >= 460800) {
		divisor = UART_CLOCK / 13 / speed;
		mdr1 = 3;
	} else {
		divisor = UART_CLOCK / 16 / speed;
		mdr1 = 0;
	}

	hci_h4p_outb(info, UART_OMAP_MDR1, 7); /* Disable UART mode */
	lcr = hci_h4p_inb(info, UART_LCR);
	hci_h4p_outb(info, UART_LCR, UART_LCR_DLAB);
	hci_h4p_outb(info, UART_DLL, divisor & 0xff);
	hci_h4p_outb(info, UART_DLM, divisor >> 8);
	hci_h4p_outb(info, UART_LCR, lcr);
	hci_h4p_outb(info, UART_OMAP_MDR1, mdr1);
}

static int hci_h4p_reset_uart(struct hci_h4p_info *info)
{
	int count = 0;

	hci_h4p_outb(info, UART_OMAP_SYSC, UART_SYSC_OMAP_RESET);
	while (!(hci_h4p_inb(info, UART_OMAP_SYSS) & UART_SYSS_RESETDONE)) {
		if (count++ > 20000) {
			dev_err(info->dev, "UART reset timeout\n");
			return -ENODEV;
		}
		udelay(1);
	}
	return 0;
}

static int hci_h4p_init_uart(struct hci_h4p_info *info)
{
	int err;

	err = hci_h4p_reset_uart(info);
	if (err < 0)
		return err;

	hci_h4p_outb(info, UART_LCR, UART_LCR_WLEN8);
	hci_h4p_outb(info, UART_OMAP_MDR1, 0x00);
	hci_h4p_outb(info, UART_OMAP_SCR, 0x80);
	hci_h4p_outb(info, UART_EFR, UART_EFR_ECB);
	hci_h4p_outb(info, UART_MCR, UART_MCR_TCRTLR);
	hci_h4p_outb(info, UART_TI752_TLR, 0x1f);
	hci_h4p_outb(info, UART_TI752_TCR, 0xef);
	hci_h4p_outb(info, UART_FCR, UART_FCR_ENABLE_FIFO |
		     UART_FCR_CLEAR_RCVR | UART_FCR_CLEAR_XMIT |
		     UART_FCR_R_TRIG_00);
	hci_h4p_outb(info, UART_IER, UART_IER_RDI);

	return 0;
}

/* ---------------- Clocks & H4+ Power Management ---------------- */

static void hci_h4p_set_clk(struct hci_h4p_info *info, int *clock, int enable)
{
	unsigned long flags;

	spin_lock_irqsave(&info->clocks_lock, flags);
	if (enable && !*clock) {
		clk_enable(info->uart_fclk);
		*clock = 1;
	} else if (!enable && *clock) {
		clk_disable(info->uart_fclk);
		*clock = 0;
	}
	spin_unlock_irqrestore(&info->clocks_lock, flags);
}

static void hci_h4p_disable_tx(struct hci_h4p_info *info)
{
	if (!info->pm_enabled)
		return;
	mod_timer(&info->tx_pm_timer, jiffies + msecs_to_jiffies(PM_TIMEOUT));
}

static void hci_h4p_enable_tx(struct hci_h4p_info *info)
{
	if (!info->pm_enabled)
		return;
	del_timer(&info->tx_pm_timer);
	if (info->tx_pm_enabled) {
		info->tx_pm_enabled = 0;
		hci_h4p_set_clk(info, &info->tx_clocks_en, 1);
		gpiod_set_value(info->bt_wakeup_gpio, 1);
	}
}

static void hci_h4p_tx_pm_timer(struct timer_list *t)
{
	struct hci_h4p_info *info = from_timer(info, t, tx_pm_timer);

	if (hci_h4p_inb(info, UART_LSR) & UART_LSR_TEMT) {
		gpiod_set_value(info->bt_wakeup_gpio, 0);
		hci_h4p_set_clk(info, &info->tx_clocks_en, 0);
		info->tx_pm_enabled = 1;
	} else {
		mod_timer(&info->tx_pm_timer, jiffies + msecs_to_jiffies(PM_TIMEOUT));
	}
}

static void hci_h4p_disable_rx(struct hci_h4p_info *info)
{
	if (!info->pm_enabled)
		return;
	mod_timer(&info->rx_pm_timer, jiffies + msecs_to_jiffies(PM_TIMEOUT));
}

static void hci_h4p_enable_rx(struct hci_h4p_info *info)
{
	unsigned long flags;

	if (!info->pm_enabled)
		return;
	del_timer(&info->rx_pm_timer);
	spin_lock_irqsave(&info->lock, flags);
	if (info->rx_pm_enabled) {
		hci_h4p_set_clk(info, &info->rx_clocks_en, 1);
		hci_h4p_outb(info, UART_IER, hci_h4p_inb(info, UART_IER) | UART_IER_RDI);
		__hci_h4p_set_auto_ctsrts(info, 1, UART_EFR_RTS);
		info->rx_pm_enabled = 0;
	}
	spin_unlock_irqrestore(&info->lock, flags);
}

static void hci_h4p_rx_pm_timer(struct timer_list *t)
{
	struct hci_h4p_info *info = from_timer(info, t, rx_pm_timer);
	unsigned long flags;

	spin_lock_irqsave(&info->lock, flags);
	if (!(hci_h4p_inb(info, UART_LSR) & UART_LSR_DR)) {
		__hci_h4p_set_auto_ctsrts(info, 0, UART_EFR_RTS);
		hci_h4p_set_rts(info, 0);
		hci_h4p_outb(info, UART_IER, hci_h4p_inb(info, UART_IER) & ~UART_IER_RDI);
		hci_h4p_set_clk(info, &info->rx_clocks_en, 0);
		info->rx_pm_enabled = 1;
	} else {
		mod_timer(&info->rx_pm_timer, jiffies + msecs_to_jiffies(PM_TIMEOUT));
	}
	spin_unlock_irqrestore(&info->lock, flags);
}

/* ---------------- Negotiation & TI BRF6150 Firmware ---------------- */

static int hci_h4p_send_alive_packet(struct hci_h4p_info *info)
{
	if (!info->alive_cmd_skb)
		return -EINVAL;

	info->alive_cmd_skb = skb_get(info->alive_cmd_skb);
	skb_queue_tail(&info->txq, info->alive_cmd_skb);
	tasklet_schedule(&info->tx_task);
	return 0;
}

static void hci_h4p_alive_packet(struct hci_h4p_info *info, struct sk_buff *skb)
{
	if (skb->len >= 2 && skb->data[1] == 0xcc)
		complete(&info->init_completion);
	else {
		dev_err(info->dev, "Unexpected alive response (0x%02x)\n",
			skb->len >= 2 ? skb->data[1] : 0xff);
		info->init_error = -EPROTO;
		complete(&info->init_completion);
	}
	kfree_skb(skb);
}

static int hci_h4p_send_negotiation(struct hci_h4p_info *info, struct sk_buff *skb)
{
	hci_h4p_change_speed(info, INIT_SPEED);

	info->init_error = 0;
	reinit_completion(&info->init_completion);
	skb_queue_tail(&info->txq, skb);
	tasklet_schedule(&info->tx_task);

	if (!wait_for_completion_interruptible_timeout(&info->init_completion,
						       msecs_to_jiffies(1500))) {
		dev_err(info->dev, "Timeout waiting for H4+ negotiation/alive\n");
		return -ETIMEDOUT;
	}

	return info->init_error;
}

static void hci_h4p_negotiation_packet(struct hci_h4p_info *info, struct sk_buff *skb)
{
	int err = 0;

	if (skb->len >= 2 && skb->data[1] == 0x20) {
		hci_h4p_set_rts(info, 0);

		err = hci_h4p_wait_for_cts(info, 0, 100);
		if (err < 0)
			goto neg_ret;

		hci_h4p_change_speed(info, MAX_BAUD_RATE);

		err = hci_h4p_wait_for_cts(info, 1, 100);
		if (err < 0)
			goto neg_ret;

		hci_h4p_set_auto_ctsrts(info, 1, UART_EFR_CTS | UART_EFR_RTS);

		err = hci_h4p_send_alive_packet(info);
		if (err < 0)
			goto neg_ret;
	} else {
		dev_err(info->dev, "H4+ negotiation rejected (0x%02x)\n",
			skb->len >= 2 ? skb->data[1] : 0xff);
		err = -EINVAL;
		goto neg_ret;
	}

	kfree_skb(skb);
	return;

neg_ret:
	info->init_error = err;
	complete(&info->init_completion);
	kfree_skb(skb);
}

static void hci_h4p_brf6150_parse_fw_event(struct hci_h4p_info *info,
					   struct sk_buff *skb)
{
	struct hci_fw_event *ev;
	int err = 0;

	if (hci_skb_pkt_type(skb) != H4_EVT_PKT) {
		dev_err(info->dev, "Got non-event fw packet (0x%02x)\n",
			hci_skb_pkt_type(skb));
		err = -EPROTO;
		goto ret;
	}

	ev = (struct hci_fw_event *)skb->data;
	if (skb->len < sizeof(*ev) || ev->hev.evt != HCI_EV_CMD_COMPLETE) {
		dev_err(info->dev, "Got non cmd_complete fw event (0x%02x)\n",
			ev->hev.evt);
		err = -EPROTO;
		goto ret;
	}

	if (ev->status != 0) {
		dev_err(info->dev, "FW command failed with status 0x%02x\n",
			ev->status);
		err = -EPROTO;
		goto ret;
	}

ret:
	kfree_skb(skb);
	info->fw_error = err;
	complete(&info->fw_completion);
}

static int hci_h4p_read_fw(struct hci_h4p_info *info, struct sk_buff_head *fw_queue)
{
	const struct firmware *fw_entry = NULL;
	const char *fw_name = (info->chip_type == N770_BT_CHIP_CSR) ?
			      "bc4fw.bin" : "brf6150fw.bin";
	size_t fw_pos = 0;
	int err;

	err = request_firmware(&fw_entry, fw_name, info->dev);
	if (err < 0 || !fw_entry) {
		dev_err(info->dev, "Failed to request firmware %s (%d)\n",
			fw_name, err);
		return err ? err : -ENOENT;
	}

	while (fw_pos < fw_entry->size) {
		unsigned int cmd_len = fw_entry->data[fw_pos++];
		struct sk_buff *skb;

		if (!cmd_len)
			break;
		if (fw_pos + cmd_len > fw_entry->size) {
			dev_err(info->dev, "Corrupted firmware %s\n", fw_name);
			err = -EMSGSIZE;
			goto out;
		}
		skb = bt_skb_alloc(cmd_len + 1, GFP_KERNEL);
		if (!skb) {
			err = -ENOMEM;
			goto out;
		}
		skb_put_data(skb, &fw_entry->data[fw_pos], cmd_len);
		fw_pos += cmd_len;
		skb_queue_tail(fw_queue, skb);
	}
	err = 0;

out:
	release_firmware(fw_entry);
	return err;
}

static int hci_h4p_brf6150_send_fw(struct hci_h4p_info *info,
				   struct sk_buff_head *fw_queue)
{
	struct sk_buff *skb;
	int count = 0;

	info->fw_error = 0;

	while ((skb = skb_dequeue(fw_queue)) != NULL) {
		reinit_completion(&info->fw_completion);
		skb_queue_tail(&info->txq, skb);
		tasklet_schedule(&info->tx_task);

		if (!wait_for_completion_timeout(&info->fw_completion, HZ)) {
			dev_err(info->dev, "Timeout sending brf6150 fw pkt #%d\n", count);
			return -ETIMEDOUT;
		}
		if (info->fw_error) {
			dev_err(info->dev, "FW error on brf6150 pkt #%d\n", count);
			return info->fw_error;
		}
		count++;
	}

	dev_info(info->dev, "Loaded TI BRF6150 firmware (%d commands)\n", count);
	return 0;
}

/* ---------------- H4+ Packet Framing & Tasklets ---------------- */

static int hci_h4p_get_hdr_len(struct hci_h4p_info *info, u8 pkt_type)
{
	switch (pkt_type) {
	case H4_EVT_PKT:
		return HCI_EVENT_HDR_SIZE;
	case H4_ACL_PKT:
		return HCI_ACL_HDR_SIZE;
	case H4_SCO_PKT:
		return HCI_SCO_HDR_SIZE;
	case H4_NEG_PKT:
	case H4_ALIVE_PKT:
		return 1; /* 1-byte dlen header (works for both BRF6150 10B and BC4 12B replies) */
	default:
		dev_err_ratelimited(info->dev, "Unknown H4+ pkt type 0x%02x\n", pkt_type);
		return -1;
	}
}

static unsigned int hci_h4p_get_data_len(struct sk_buff *skb)
{
	switch (hci_skb_pkt_type(skb)) {
	case H4_EVT_PKT:
		return ((struct hci_event_hdr *)skb->data)->plen;
	case H4_ACL_PKT:
		return le16_to_cpu(((struct hci_acl_hdr *)skb->data)->dlen);
	case H4_SCO_PKT:
		return ((struct hci_sco_hdr *)skb->data)->dlen;
	case H4_NEG_PKT:
	case H4_ALIVE_PKT:
		return skb->data[0];
	default:
		return 0;
	}
}

static void hci_h4p_recv_frame(struct hci_h4p_info *info, struct sk_buff *skb)
{
	u8 ptype = hci_skb_pkt_type(skb);

	if (ptype == H4_NEG_PKT) {
		hci_h4p_negotiation_packet(info, skb);
		return;
	}
	if (ptype == H4_ALIVE_PKT) {
		hci_h4p_alive_packet(info, skb);
		return;
	}
	if (unlikely(!info->running))
		hci_h4p_brf6150_parse_fw_event(info, skb);
	else
		hci_recv_frame(info->hdev, skb);
}

static void hci_h4p_rx_tasklet(struct tasklet_struct *t)
{
	struct hci_h4p_info *info = from_tasklet(info, t, rx_task);
	unsigned long flags;
	u8 byte;

	while (hci_h4p_inb(info, UART_LSR) & UART_LSR_DR) {
		byte = hci_h4p_inb(info, UART_RX);
		if (info->garbage_bytes) {
			info->garbage_bytes--;
			continue;
		}
		if (!info->rx_skb) {
			info->rx_skb = bt_skb_alloc(HCI_MAX_FRAME_SIZE, GFP_ATOMIC);
			if (!info->rx_skb) {
				dev_err_ratelimited(info->dev, "RX skb alloc failed\n");
				goto finish_task;
			}
			info->rx_state = WAIT_FOR_PKT_TYPE;
		}
		info->hdev->stat.byte_rx++;

		switch (info->rx_state) {
		case WAIT_FOR_PKT_TYPE:
			hci_skb_pkt_type(info->rx_skb) = byte;
			info->rx_count = hci_h4p_get_hdr_len(info, byte);
			if (info->rx_count < 0) {
				info->hdev->stat.err_rx++;
				kfree_skb(info->rx_skb);
				info->rx_skb = NULL;
			} else {
				info->rx_state = WAIT_FOR_HEADER;
			}
			break;

		case WAIT_FOR_HEADER:
			info->rx_count--;
			skb_put_u8(info->rx_skb, byte);
			if (info->rx_count == 0) {
				info->rx_count = hci_h4p_get_data_len(info->rx_skb);
				if (info->rx_count > skb_tailroom(info->rx_skb)) {
					dev_err_ratelimited(info->dev, "RX frame too long (%ld)\n",
							    info->rx_count);
					info->garbage_bytes = info->rx_count -
							      skb_tailroom(info->rx_skb);
					kfree_skb(info->rx_skb);
					info->rx_skb = NULL;
					break;
				}
				if (info->rx_count == 0) {
					hci_h4p_recv_frame(info, info->rx_skb);
					info->rx_skb = NULL;
					info->rx_state = WAIT_FOR_PKT_TYPE;
				} else {
					info->rx_state = WAIT_FOR_DATA;
				}
			}
			break;

		case WAIT_FOR_DATA:
			info->rx_count--;
			skb_put_u8(info->rx_skb, byte);
			if (info->rx_count == 0) {
				/* BRF6150 negotiates NOKIA_PROTO_BYTE (0x4c): byte-aligned, no pad byte */
				hci_h4p_recv_frame(info, info->rx_skb);
				info->rx_skb = NULL;
				info->rx_state = WAIT_FOR_PKT_TYPE;
			}
			break;

		default:
			WARN_ON_ONCE(1);
			break;
		}
	}

finish_task:
	spin_lock_irqsave(&info->lock, flags);
	hci_h4p_outb(info, UART_IER, hci_h4p_inb(info, UART_IER) | UART_IER_RDI);
	spin_unlock_irqrestore(&info->lock, flags);
}

static void hci_h4p_tx_tasklet(struct tasklet_struct *t)
{
	struct hci_h4p_info *info = from_tasklet(info, t, tx_task);
	unsigned int sent = 0;
	unsigned long flags;
	struct sk_buff *skb;

	skb = skb_dequeue(&info->txq);
	if (!skb) {
		hci_h4p_disable_tx(info);
		return;
	}

	while (!(hci_h4p_inb(info, UART_OMAP_SSR) & UART_OMAP_SSR_TXFULL) &&
	       sent < skb->len) {
		hci_h4p_outb(info, UART_TX, skb->data[sent]);
		sent++;
	}

	info->hdev->stat.byte_tx += sent;
	if (skb->len == sent) {
		kfree_skb(skb);
	} else {
		skb_pull(skb, sent);
		skb_queue_head(&info->txq, skb);
	}

	spin_lock_irqsave(&info->lock, flags);
	hci_h4p_outb(info, UART_IER, hci_h4p_inb(info, UART_IER) | UART_IER_THRI);
	spin_unlock_irqrestore(&info->lock, flags);
}

static irqreturn_t hci_h4p_interrupt(int irq, void *data)
{
	struct hci_h4p_info *info = data;
	unsigned long flags;
	u8 iir;

	iir = hci_h4p_inb(info, UART_IIR);
	if (iir & UART_IIR_NO_INT)
		return IRQ_NONE;

	iir &= UART_IIR_ID;

	if (iir == UART_IIR_MSI) {
		(void)hci_h4p_inb(info, UART_MSR);
		return IRQ_HANDLED;
	}
	if (iir == UART_IIR_RLSI) {
		(void)hci_h4p_inb(info, UART_RX);
		(void)hci_h4p_inb(info, UART_LSR);
		return IRQ_HANDLED;
	}
	if (iir == UART_IIR_RDI || iir == UART_IIR_RX_TIMEOUT) {
		spin_lock_irqsave(&info->lock, flags);
		hci_h4p_outb(info, UART_IER, hci_h4p_inb(info, UART_IER) & ~UART_IER_RDI);
		spin_unlock_irqrestore(&info->lock, flags);
		tasklet_schedule(&info->rx_task);
		return IRQ_HANDLED;
	}
	if (iir == UART_IIR_THRI) {
		spin_lock_irqsave(&info->lock, flags);
		hci_h4p_outb(info, UART_IER, hci_h4p_inb(info, UART_IER) & ~UART_IER_THRI);
		spin_unlock_irqrestore(&info->lock, flags);
		tasklet_schedule(&info->tx_task);
		return IRQ_HANDLED;
	}

	return IRQ_HANDLED;
}

static irqreturn_t hci_h4p_wakeup_interrupt(int irq, void *data)
{
	struct hci_h4p_info *info = data;
	int should_wakeup;

	if (!info->hdev || !info->running)
		return IRQ_HANDLED;

	should_wakeup = gpiod_get_value(info->host_wakeup_gpio);
	if (should_wakeup)
		hci_h4p_enable_rx(info);
	else
		hci_h4p_disable_rx(info);

	return IRQ_HANDLED;
}

/* ---------------- Chip Reset & HCI Device Callbacks ---------------- */

static int hci_h4p_reset(struct hci_h4p_info *info)
{
	int err;

	err = hci_h4p_init_uart(info);
	if (err < 0)
		return err;

	hci_h4p_set_rts(info, 0);

	gpiod_set_value(info->reset_gpio, 0);
	msleep(100);
	gpiod_set_value(info->bt_wakeup_gpio, 1);
	gpiod_set_value(info->reset_gpio, 1);
	msleep(100);

	err = hci_h4p_wait_for_cts(info, 1, 50);
	if (err < 0) {
		dev_err(info->dev, "No CTS from BRF6150 after reset\n");
		return err;
	}

	hci_h4p_set_rts(info, 1);
	return 0;
}

static int hci_h4p_hci_flush(struct hci_dev *hdev)
{
	struct hci_h4p_info *info = hci_get_drvdata(hdev);

	skb_queue_purge(&info->txq);
	return 0;
}

static int hci_h4p_hci_open(struct hci_dev *hdev)
{
	struct hci_h4p_info *info = hci_get_drvdata(hdev);
	struct sk_buff *neg_cmd_skb = NULL;
	struct sk_buff_head fw_queue;
	int err;

	if (info->running)
		return 0;

	skb_queue_head_init(&fw_queue);
	err = hci_h4p_read_fw(info, &fw_queue);
	if (err < 0)
		return err;

	neg_cmd_skb = skb_dequeue(&fw_queue);
	info->alive_cmd_skb = skb_dequeue(&fw_queue);
	if (!neg_cmd_skb || !info->alive_cmd_skb) {
		err = -EPROTO;
		goto err_clean;
	}

	hci_h4p_set_clk(info, &info->tx_clocks_en, 1);
	hci_h4p_set_clk(info, &info->rx_clocks_en, 1);

	tasklet_enable(&info->tx_task);
	tasklet_enable(&info->rx_task);
	info->rx_state = WAIT_FOR_PKT_TYPE;
	info->rx_count = 0;
	info->garbage_bytes = 0;
	info->rx_skb = NULL;
	info->pm_enabled = 0;
	info->running = false;

	err = hci_h4p_reset(info);
	if (err < 0)
		goto err_clean;

	err = hci_h4p_send_negotiation(info, neg_cmd_skb);
	neg_cmd_skb = NULL;
	if (err < 0)
		goto err_clean;

	err = hci_h4p_brf6150_send_fw(info, &fw_queue);
	if (err < 0)
		goto err_clean;

	kfree_skb(info->alive_cmd_skb);
	info->alive_cmd_skb = NULL;
	info->running = true;
	info->pm_enabled = 1;
	info->tx_pm_enabled = 1;
	info->rx_pm_enabled = 0;

	dev_info(info->dev, "hci_h4p: %s up and running (BRF6150 921600 baud)\n",
		 hdev->name);
	return 0;

err_clean:
	hci_h4p_hci_flush(hdev);
	tasklet_disable(&info->tx_task);
	tasklet_disable(&info->rx_task);
	hci_h4p_reset_uart(info);
	hci_h4p_set_clk(info, &info->tx_clocks_en, 0);
	hci_h4p_set_clk(info, &info->rx_clocks_en, 0);
	gpiod_set_value(info->reset_gpio, 0);
	gpiod_set_value(info->bt_wakeup_gpio, 0);
	skb_queue_purge(&fw_queue);
	kfree_skb(neg_cmd_skb);
	kfree_skb(info->alive_cmd_skb);
	info->alive_cmd_skb = NULL;
	kfree_skb(info->rx_skb);
	info->rx_skb = NULL;
	info->running = false;
	return err;
}

static int hci_h4p_hci_close(struct hci_dev *hdev)
{
	struct hci_h4p_info *info = hci_get_drvdata(hdev);

	if (!info->running)
		return 0;

	info->running = false;
	info->pm_enabled = 0;
	hci_h4p_hci_flush(hdev);
	del_timer_sync(&info->tx_pm_timer);
	del_timer_sync(&info->rx_pm_timer);
	tasklet_disable(&info->tx_task);
	tasklet_disable(&info->rx_task);
	hci_h4p_set_clk(info, &info->tx_clocks_en, 1);
	hci_h4p_set_clk(info, &info->rx_clocks_en, 1);
	hci_h4p_reset_uart(info);
	hci_h4p_set_clk(info, &info->tx_clocks_en, 0);
	hci_h4p_set_clk(info, &info->rx_clocks_en, 0);
	gpiod_set_value(info->reset_gpio, 0);
	gpiod_set_value(info->bt_wakeup_gpio, 0);
	kfree_skb(info->rx_skb);
	info->rx_skb = NULL;

	return 0;
}

static int hci_h4p_hci_send_frame(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct hci_h4p_info *info = hci_get_drvdata(hdev);

	if (!info->running) {
		kfree_skb(skb);
		return -EIO;
	}

	switch (hci_skb_pkt_type(skb)) {
	case HCI_COMMAND_PKT:
		hdev->stat.cmd_tx++;
		break;
	case HCI_ACLDATA_PKT:
		hdev->stat.acl_tx++;
		break;
	case HCI_SCODATA_PKT:
		hdev->stat.sco_tx++;
		break;
	}

	/* Prepend H4 packet type (BRF6150 uses NOKIA_PROTO_BYTE 0x4c: byte-aligned) */
	*(u8 *)skb_push(skb, 1) = hci_skb_pkt_type(skb);

	hci_h4p_enable_tx(info);
	skb_queue_tail(&info->txq, skb);
	tasklet_schedule(&info->tx_task);

	return 0;
}

static int hci_h4p_ti_set_bdaddr(struct hci_dev *hdev, const bdaddr_t *bdaddr)
{
	struct sk_buff *skb;

	skb = __hci_cmd_sync(hdev, 0xfc06, 6, bdaddr->b, HCI_INIT_TIMEOUT);
	if (IS_ERR(skb))
		return PTR_ERR(skb);
	kfree_skb(skb);
	return 0;
}

/* ---------------- Platform Driver Probe & Remove ---------------- */

static int hci_h4p_probe(struct platform_device *pdev)
{
	const struct n770_h4p_pdata *pdata = dev_get_platdata(&pdev->dev);
	struct hci_h4p_info *info;
	struct hci_dev *hdev;
	int err;

	if (!pdata || !pdata->clk_name) {
		dev_err(&pdev->dev, "Missing n770_h4p_pdata\n");
		return -ENODATA;
	}

	info = devm_kzalloc(&pdev->dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	info->dev = &pdev->dev;
	info->chip_type = pdata->chip_type;
	info->bt_sysclk = pdata->bt_sysclk;
	memcpy(info->bdaddr, pdata->bd_addr, 6);

	spin_lock_init(&info->lock);
	spin_lock_init(&info->clocks_lock);
	skb_queue_head_init(&info->txq);
	init_completion(&info->init_completion);
	init_completion(&info->fw_completion);
	timer_setup(&info->tx_pm_timer, hci_h4p_tx_pm_timer, 0);
	timer_setup(&info->rx_pm_timer, hci_h4p_rx_pm_timer, 0);
	tasklet_setup(&info->tx_task, hci_h4p_tx_tasklet);
	tasklet_setup(&info->rx_task, hci_h4p_rx_tasklet);
	tasklet_disable(&info->tx_task);
	tasklet_disable(&info->rx_task);

	info->reset_gpio = devm_gpiod_get(&pdev->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(info->reset_gpio))
		return dev_err_probe(&pdev->dev, PTR_ERR(info->reset_gpio),
				     "Cannot get reset GPIO\n");

	info->bt_wakeup_gpio = devm_gpiod_get(&pdev->dev, "bt_wakeup", GPIOD_OUT_LOW);
	if (IS_ERR(info->bt_wakeup_gpio))
		return dev_err_probe(&pdev->dev, PTR_ERR(info->bt_wakeup_gpio),
				     "Cannot get bt_wakeup GPIO\n");

	info->host_wakeup_gpio = devm_gpiod_get(&pdev->dev, "host_wakeup", GPIOD_IN);
	if (IS_ERR(info->host_wakeup_gpio))
		return dev_err_probe(&pdev->dev, PTR_ERR(info->host_wakeup_gpio),
				     "Cannot get host_wakeup GPIO\n");

	info->uart_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(info->uart_base))
		return PTR_ERR(info->uart_base);

	info->irq = platform_get_irq(pdev, 0);
	if (info->irq < 0)
		return info->irq;

	info->uart_fclk = clk_get(NULL, pdata->clk_name);
	if (IS_ERR(info->uart_fclk))
		return dev_err_probe(&pdev->dev, PTR_ERR(info->uart_fclk),
				     "Cannot get UART clock %s\n", pdata->clk_name);

	clk_set_rate(info->uart_fclk, UART_CLOCK);
	err = clk_prepare(info->uart_fclk);
	if (err)
		goto err_clk_put;

	err = request_irq(info->irq, hci_h4p_interrupt, 0, "hci_h4p", info);
	if (err < 0) {
		dev_err(&pdev->dev, "Unable to request UART IRQ %d (%d)\n",
			info->irq, err);
		goto err_clk_unprep;
	}

	info->wake_irq = gpiod_to_irq(info->host_wakeup_gpio);
	if (info->wake_irq < 0) {
		err = info->wake_irq;
		goto err_free_irq;
	}

	err = request_irq(info->wake_irq, hci_h4p_wakeup_interrupt,
			  IRQF_TRIGGER_FALLING | IRQF_TRIGGER_RISING,
			  "hci_h4p_wkup", info);
	if (err < 0) {
		dev_err(&pdev->dev, "Unable to request wakeup IRQ %d (%d)\n",
			info->wake_irq, err);
		goto err_free_irq;
	}

	/* Probe hardware responsiveness (reset + CTS assert) */
	hci_h4p_set_clk(info, &info->tx_clocks_en, 1);
	hci_h4p_set_auto_ctsrts(info, 0, UART_EFR_CTS | UART_EFR_RTS);
	err = hci_h4p_reset(info);
	gpiod_set_value(info->reset_gpio, 0);
	gpiod_set_value(info->bt_wakeup_gpio, 0);
	hci_h4p_set_clk(info, &info->tx_clocks_en, 0);
	if (err < 0) {
		dev_err(&pdev->dev, "BRF6150 probe reset failed (%d)\n", err);
		goto err_free_wake;
	}

	hdev = hci_alloc_dev();
	if (!hdev) {
		err = -ENOMEM;
		goto err_free_wake;
	}

	info->hdev = hdev;
	hdev->bus = HCI_UART;
	hci_set_drvdata(hdev, info);
	SET_HCIDEV_DEV(hdev, &pdev->dev);

	hdev->open = hci_h4p_hci_open;
	hdev->close = hci_h4p_hci_close;
	hdev->flush = hci_h4p_hci_flush;
	hdev->send = hci_h4p_hci_send_frame;
	hdev->set_bdaddr = hci_h4p_ti_set_bdaddr;

	platform_set_drvdata(pdev, info);

	err = hci_register_dev(hdev);
	if (err < 0) {
		dev_err(&pdev->dev, "Can't register HCI device (%d)\n", err);
		hci_free_dev(hdev);
		goto err_free_wake;
	}

	dev_info(&pdev->dev,
		 "Registered Nokia 770 TI BRF6150 Bluetooth (UART%u, IRQ %d, chip=%u, sysclk=%u)\n",
		 pdata->bt_uart, info->irq, pdata->chip_type, pdata->bt_sysclk);
	return 0;

err_free_wake:
	free_irq(info->wake_irq, info);
err_free_irq:
	free_irq(info->irq, info);
err_clk_unprep:
	clk_unprepare(info->uart_fclk);
err_clk_put:
	clk_put(info->uart_fclk);
	return err;
}

static void hci_h4p_remove(struct platform_device *pdev)
{
	struct hci_h4p_info *info = platform_get_drvdata(pdev);

	hci_h4p_hci_close(info->hdev);
	hci_unregister_dev(info->hdev);
	hci_free_dev(info->hdev);
	tasklet_kill(&info->tx_task);
	tasklet_kill(&info->rx_task);
	free_irq(info->wake_irq, info);
	free_irq(info->irq, info);
	clk_unprepare(info->uart_fclk);
	clk_put(info->uart_fclk);
}

static struct platform_driver hci_h4p_driver = {
	.probe		= hci_h4p_probe,
	.remove_new	= hci_h4p_remove,
	.driver		= {
		.name	= "hci_h4p",
	},
};

module_platform_driver(hci_h4p_driver);

MODULE_ALIAS("platform:hci_h4p");
MODULE_DESCRIPTION("Nokia 770 TI BRF6150 Bluetooth H4+ driver");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("brf6150fw.bin");
