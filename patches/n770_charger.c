// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nokia 770 (SU-18) Retu + Tahvo Battery Monitor & Safe Li-Ion Charger Driver
 *
 * Uses Retu ADC (VBAT, VCHG, BATTEMP, BSI, GND2) and Tahvo PWM charger
 * (TAHVO_REG_CHGCTL, TAHVO_REG_CHGCURR, TAHVO_REG_BATCURR) via the
 * mainline retu-mfd driver.
 *
 * Conservative Li-Ion CC/CV charging profile with hardware sanity checks,
 * 4.12 V CV ceiling, 4.18 V hard cutoff, precharge trickle, and 4 h timeout.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mfd/retu.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

/* Retu registers */
#define RETU_REG_ASICR			0x00
#define RETU_REG_ASICR_VILMA		BIT(7)
#define RETU_REG_ADCR			0x08
#define RETU_REG_ADCSCR			0x09
#define RETU_STATUS_BATAVAIL		0x0100
#define RETU_STATUS_CHGPLUG		0x1000

/* Retu ADC channels */
#define RETU_ADC_BSI			0x01
#define RETU_ADC_BATTEMP		0x02
#define RETU_ADC_CHGVOLT		0x03
#define RETU_ADC_BATTVOLT		0x08
#define RETU_ADC_GND2			0x09

/* Tahvo charger & backlight registers */
#define TAHVO_REG_CHGCURR		0x04
#define TAHVO_REG_LEDPWM		0x05
#define TAHVO_REG_CHGCTL		0x08
#define TAHVO_REG_BATCURR		0x0d
#define TAHVO_LEDPWM_MAX		127

#define TAHVO_CHGCTL_EN			0x0001
#define TAHVO_CHGCTL_PWMOVR		0x0004
#define TAHVO_CHGCTL_PWMOVRZERO		0x0008
#define TAHVO_CHGCTL_CURMEAS		0x0040
#define TAHVO_CHGCTL_CURTIMRST		0x0080

/* Conservative Li-Ion safety limits for BP-5L (3.7 V nominal, 4.20 V max) */
#define N770_V_PRECHARGE_MV		3100
#define N770_V_TAPER_START_MV		4020
#define N770_V_RECHARGE_MV		3950
#define N770_V_CV_TARGET_MV		4120
#define N770_V_HARD_MAX_MV		4180

#define N770_VCHG_MIN_MV		3200
#define N770_VCHG_MAX_MV		11000	/* Nokia AC-4/ACP-12 open-circuit is ~8.4-9.5V */

#define N770_PWM_DEFAULT_MAX		0xf0	/* up to 94% PWM (feeds shared VBAT + system load) */
#define N770_CURR_TARGET_PRECHG		100	/* gentle net trickle when VBAT < 3.1V */
#define N770_CURR_TARGET_CC		320	/* conservative net charge current */
#define N770_CURR_TARGET_TAPER		150
#define N770_CURR_DONE_RAW		35
#define N770_CV_DONE_TICKS		15	/* 30 s at 2 s interval */
#define N770_MAX_CHG_SECS		(4 * 3600)

#define N770_POLL_CHARGING_MS		2000
#define N770_POLL_IDLE_MS		4000

enum n770_chg_state {
	CHG_IDLE = 0,
	CHG_PRECHARGE,
	CHG_CC,
	CHG_CV,
	CHG_FULL,
	CHG_FAULT,
};

struct n770_chg {
	struct device *dev;
	struct retu_dev *retu;
	struct retu_dev *tahvo;
	bool is_vilma;

	struct power_supply *psy_bat;
	struct power_supply *psy_ac;
	struct delayed_work work;
	struct notifier_block reboot_nb;
	struct mutex lock;

	bool charge_enable;
	unsigned int max_pwm;

	enum n770_chg_state state;
	unsigned int pwm;
	unsigned int cv_done_ticks;
	unsigned int vchg_bad_cnt;
	unsigned long chg_start_jiffies;

	/* Latest measurements */
	bool bat_present;
	bool chg_present;
	u16 retu_status;
	int raw_gnd;
	int raw_vbat;
	int raw_vchg;
	int raw_temp;
	int raw_bsi;
	int raw_curr;
	int vbat_mv;
	int vchg_mv;
	int temp_dc;	/* tenths of deg C */
	int cap_pct;
};

static DEFINE_MUTEX(n770_bind_lock);
static struct retu_dev *g_retu_dev;
static struct retu_dev *g_tahvo_dev;
static struct device *g_tahvo_pdev;
static struct n770_chg *g_chg;

static const char *n770_state_name(enum n770_chg_state st)
{
	switch (st) {
	case CHG_IDLE:		return "IDLE";
	case CHG_PRECHARGE:	return "PRECHARGE";
	case CHG_CC:		return "CC";
	case CHG_CV:		return "CV";
	case CHG_FULL:		return "FULL";
	case CHG_FAULT:		return "FAULT";
	default:		return "UNKNOWN";
	}
}

static int n770_retu_read_adc(struct n770_chg *chg, int channel)
{
	int ret;

	if (channel == RETU_ADC_BATTVOLT && chg->is_vilma) {
		int scr = retu_read(chg->retu, RETU_REG_ADCSCR);
		int ch = (retu_read(chg->retu, RETU_REG_ADCR) >> 10) & 0xf;

		if (scr >= 0 && (scr & 0xff) != 0 && ch != RETU_ADC_BATTVOLT)
			retu_write(chg->retu, RETU_REG_ADCSCR, scr & ~0xff);
	}

	ret = retu_write(chg->retu, RETU_REG_ADCR, channel << 10);
	if (ret < 0)
		return ret;

	ret = retu_read(chg->retu, RETU_REG_ADCR);
	if (ret < 0)
		return ret;

	if (chg->is_vilma)
		retu_write(chg->retu, RETU_REG_ADCR, 1 << 13);

	return ret & 0x3ff;
}

static int n770_retu_adc_avg(struct n770_chg *chg, int channel, int samples)
{
	int i, sum = 0, v;

	for (i = 0; i < samples; i++) {
		v = n770_retu_read_adc(chg, channel);
		if (v < 0)
			return v;
		sum += v;
	}
	return sum / samples;
}

static int n770_adc_to_vbat_mv(int raw)
{
	if (raw <= 0x37)
		return 2800;
	return 2800 + ((raw - 0x37) * 1400) / (0x236 - 0x37);
}

static int n770_adc_to_vchg_mv(int raw)
{
	if (raw <= 0)
		return 0;
	return (raw * 10000) / 586;
}

static int n770_adc_to_temp_dc(int raw)
{
	if (raw <= 0 || raw >= 1024)
		return 250;
	return 800 - (raw * 2);
}

static int n770_mv_to_capacity(int mv)
{
	static const struct { int mv; int pct; } tbl[] = {
		{ 3350,   0 },
		{ 3550,  10 },
		{ 3680,  25 },
		{ 3760,  45 },
		{ 3850,  65 },
		{ 3960,  82 },
		{ 4080,  96 },
		{ 4120, 100 },
	};
	int i;

	if (mv <= tbl[0].mv)
		return 0;
	if (mv >= tbl[ARRAY_SIZE(tbl) - 1].mv)
		return 100;
	for (i = 1; i < ARRAY_SIZE(tbl); i++) {
		if (mv <= tbl[i].mv) {
			int dm = tbl[i].mv - tbl[i - 1].mv;
			int dp = tbl[i].pct - tbl[i - 1].pct;

			return tbl[i - 1].pct + ((mv - tbl[i - 1].mv) * dp) / dm;
		}
	}
	return 100;
}

static void n770_tahvo_maskset(struct n770_chg *chg, u8 reg, u16 mask, u16 val)
{
	int cur = retu_read(chg->tahvo, reg);

	if (cur < 0)
		return;
	cur = (cur & ~mask) | (val & mask);
	retu_write(chg->tahvo, reg, cur);
}

static int n770_read_batcurr(struct n770_chg *chg)
{
	int i, sum = 0, v;

	for (i = 0; i < 3; i++) {
		v = retu_read(chg->tahvo, TAHVO_REG_BATCURR);
		if (v < 0)
			return 0;
		sum += (s16)(u16)v;
	}
	return sum / 3;
}

static void n770_hw_stop_charging(struct n770_chg *chg)
{
	chg->pwm = 0;
	chg->cv_done_ticks = 0;
	retu_write(chg->tahvo, TAHVO_REG_CHGCURR, 0);
	n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
			   TAHVO_CHGCTL_EN | TAHVO_CHGCTL_PWMOVR |
			   TAHVO_CHGCTL_PWMOVRZERO | TAHVO_CHGCTL_CURMEAS,
			   0);
}

static void n770_hw_start_charging(struct n770_chg *chg)
{
	chg->pwm = 0x50; /* start high enough to cover system load immediately */
	chg->cv_done_ticks = 0;
	chg->chg_start_jiffies = jiffies;
	retu_write(chg->tahvo, TAHVO_REG_CHGCURR, chg->pwm);
	n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
			   TAHVO_CHGCTL_EN | TAHVO_CHGCTL_PWMOVR |
			   TAHVO_CHGCTL_PWMOVRZERO | TAHVO_CHGCTL_CURMEAS,
			   TAHVO_CHGCTL_EN | TAHVO_CHGCTL_CURMEAS);
}

static void n770_chg_work(struct work_struct *work)
{
	struct n770_chg *chg = container_of(to_delayed_work(work),
					    struct n770_chg, work);
	int status, gnd, vbat_raw, vchg_raw, temp_raw, bsi_raw, curr = 0;
	bool was_charging, prev_chg_present;
	unsigned int poll_ms = N770_POLL_IDLE_MS;

	mutex_lock(&chg->lock);

	prev_chg_present = chg->chg_present;
	was_charging = (chg->state == CHG_PRECHARGE ||
			chg->state == CHG_CC ||
			chg->state == CHG_CV);

	status = retu_read(chg->retu, RETU_REG_STATUS);
	if (status < 0) {
		n770_hw_stop_charging(chg);
		chg->state = CHG_FAULT;
		goto out_resched;
	}
	chg->retu_status = (u16)status;
	chg->bat_present = !!(status & RETU_STATUS_BATAVAIL);
	chg->chg_present = !!(status & RETU_STATUS_CHGPLUG);

	/* ADC sanity check on GND2 channel */
	gnd = n770_retu_read_adc(chg, RETU_ADC_GND2);
	if (gnd < 0 || gnd > 15) {
		dev_warn_ratelimited(chg->dev,
				     "ADC GND2 sanity failed (%d), stopping charger\n",
				     gnd);
		n770_hw_stop_charging(chg);
		chg->raw_gnd = gnd;
		chg->state = CHG_FAULT;
		goto out_resched;
	}
	chg->raw_gnd = gnd;

	if (was_charging) {
		/* Measure charge current with steady 100% PWM pulse */
		n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
				   TAHVO_CHGCTL_PWMOVR | TAHVO_CHGCTL_PWMOVRZERO,
				   TAHVO_CHGCTL_PWMOVR);
		usleep_range(1000, 1500);
		curr = n770_read_batcurr(chg);

		if (chg->vbat_mv >= 3700) {
			/* Battery has enough charge to hold the rail for a brief 2ms open-circuit VBAT check */
			n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
					   TAHVO_CHGCTL_PWMOVR | TAHVO_CHGCTL_PWMOVRZERO,
					   TAHVO_CHGCTL_PWMOVR | TAHVO_CHGCTL_PWMOVRZERO);
			usleep_range(1500, 2000);
			vbat_raw = n770_retu_adc_avg(chg, RETU_ADC_BATTVOLT, 2);
			vchg_raw = n770_retu_read_adc(chg, RETU_ADC_CHGVOLT);
			n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
					   TAHVO_CHGCTL_PWMOVR | TAHVO_CHGCTL_PWMOVRZERO,
					   0);
		} else {
			/* Low/high-ESR battery: NEVER pause AC power to the shared VBAT rail (prevents UVLO reboots) */
			n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
					   TAHVO_CHGCTL_PWMOVR | TAHVO_CHGCTL_PWMOVRZERO,
					   0);
			vbat_raw = n770_retu_adc_avg(chg, RETU_ADC_BATTVOLT, 3);
			vchg_raw = n770_retu_adc_avg(chg, RETU_ADC_CHGVOLT, 2);
		}
	} else {
		vbat_raw = n770_retu_adc_avg(chg, RETU_ADC_BATTVOLT, 5);
		vchg_raw = n770_retu_adc_avg(chg, RETU_ADC_CHGVOLT, 3);
		/* Brief discharge current sample */
		n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
				   TAHVO_CHGCTL_EN | TAHVO_CHGCTL_PWMOVR |
				   TAHVO_CHGCTL_PWMOVRZERO | TAHVO_CHGCTL_CURMEAS,
				   TAHVO_CHGCTL_EN | TAHVO_CHGCTL_PWMOVR |
				   TAHVO_CHGCTL_PWMOVRZERO | TAHVO_CHGCTL_CURMEAS);
		curr = n770_read_batcurr(chg);
		n770_tahvo_maskset(chg, TAHVO_REG_CHGCTL,
				   TAHVO_CHGCTL_EN | TAHVO_CHGCTL_PWMOVR |
				   TAHVO_CHGCTL_PWMOVRZERO | TAHVO_CHGCTL_CURMEAS,
				   0);
	}

	temp_raw = n770_retu_adc_avg(chg, RETU_ADC_BATTEMP, 3);
	bsi_raw  = n770_retu_adc_avg(chg, RETU_ADC_BSI, 3);

	if (vbat_raw < 0 || vchg_raw < 0) {
		n770_hw_stop_charging(chg);
		chg->state = CHG_FAULT;
		goto out_resched;
	}

	chg->raw_vbat = vbat_raw;
	chg->raw_vchg = vchg_raw;
	chg->raw_temp = temp_raw;
	chg->raw_bsi  = bsi_raw;
	chg->raw_curr = curr;
	chg->vbat_mv  = n770_adc_to_vbat_mv(vbat_raw);
	chg->vchg_mv  = n770_adc_to_vchg_mv(vchg_raw);
	chg->temp_dc  = n770_adc_to_temp_dc(temp_raw);
	chg->cap_pct  = n770_mv_to_capacity(chg->vbat_mv);

	if (chg->chg_present != prev_chg_present) {
		dev_info(chg->dev, "AC charger %s (vchg=%dmV vbat=%dmV)\n",
			 chg->chg_present ? "plugged in" : "unplugged",
			 chg->vchg_mv, chg->vbat_mv);
		if (!chg->chg_present && chg->state == CHG_FULL)
			chg->state = CHG_IDLE;
		if (!chg->chg_present && chg->state == CHG_FAULT)
			chg->state = CHG_IDLE;
	}

	/* If charger unplugged, battery absent, or charging disabled -> ensure OFF */
	if (!chg->chg_present || !chg->bat_present || !chg->charge_enable) {
		if (was_charging) {
			n770_hw_stop_charging(chg);
			dev_info(chg->dev, "Charging stopped (vbat=%dmV)\n", chg->vbat_mv);
		}
		if (chg->state != CHG_FULL)
			chg->state = CHG_IDLE;
		goto out_notify;
	}

	/* Check charger voltage sanity (require 3 consecutive bad samples to ignore transient load sags) */
	if (chg->vchg_mv < N770_VCHG_MIN_MV || chg->vchg_mv > N770_VCHG_MAX_MV) {
		chg->vchg_bad_cnt++;
		if (chg->vchg_bad_cnt >= 3) {
			if (was_charging) {
				dev_warn(chg->dev, "Charger voltage out of range (%dmV x%u), stopping\n",
					 chg->vchg_mv, chg->vchg_bad_cnt);
				n770_hw_stop_charging(chg);
			}
			chg->state = CHG_IDLE;
			goto out_notify;
		}
	} else {
		chg->vchg_bad_cnt = 0;
	}

	/* Hard over-voltage safety cutoff */
	if (chg->vbat_mv >= N770_V_HARD_MAX_MV) {
		if (was_charging) {
			dev_info(chg->dev, "Hard max voltage reached (%dmV), charge complete\n",
				 chg->vbat_mv);
			n770_hw_stop_charging(chg);
		}
		chg->state = CHG_FULL;
		goto out_notify;
	}

	/* If FULL, stay off until battery drops below recharge hysteresis */
	if (chg->state == CHG_FULL) {
		if (chg->vbat_mv < N770_V_RECHARGE_MV) {
			dev_info(chg->dev, "VBAT dropped to %dmV, resuming charge\n",
				 chg->vbat_mv);
			chg->state = CHG_IDLE;
		} else {
			goto out_notify;
		}
	}

	/* Start charging if currently idle/fault */
	if (!was_charging) {
		n770_hw_start_charging(chg);
		chg->state = (chg->vbat_mv < N770_V_PRECHARGE_MV) ?
			     CHG_PRECHARGE : CHG_CC;
		dev_info(chg->dev, "Started charging (%s, vbat=%dmV vchg=%dmV pwm=0x%02x)\n",
			 n770_state_name(chg->state), chg->vbat_mv, chg->vchg_mv, chg->pwm);
		poll_ms = N770_POLL_CHARGING_MS;
		goto out_notify;
	}

	/* Hard 4-hour safety timeout */
	if (time_after(jiffies, chg->chg_start_jiffies + msecs_to_jiffies(N770_MAX_CHG_SECS * 1000UL))) {
		dev_info(chg->dev, "Max charge session timeout (4h) reached, stopping (vbat=%dmV)\n",
			 chg->vbat_mv);
		n770_hw_stop_charging(chg);
		chg->state = CHG_FULL;
		goto out_notify;
	}

	/* Active CC / CV regulation */
	poll_ms = N770_POLL_CHARGING_MS;

	if (chg->vbat_mv >= N770_V_CV_TARGET_MV || chg->state == CHG_CV) {
		chg->state = CHG_CV;
		if (chg->vbat_mv >= N770_V_CV_TARGET_MV) {
			chg->pwm = (chg->pwm > 4) ? (chg->pwm - 4) : 0;
		} else if (chg->vbat_mv < N770_V_CV_TARGET_MV - 25 &&
			   chg->pwm < chg->max_pwm && curr < N770_CURR_TARGET_TAPER) {
			chg->pwm += 1;
		}

		if (chg->pwm <= 8 || (curr >= 0 && curr < N770_CURR_DONE_RAW))
			chg->cv_done_ticks++;
		else
			chg->cv_done_ticks = 0;

		if (chg->cv_done_ticks >= N770_CV_DONE_TICKS) {
			dev_info(chg->dev, "Battery fully charged (vbat=%dmV curr=%d)\n",
				 chg->vbat_mv, curr);
			n770_hw_stop_charging(chg);
			chg->state = CHG_FULL;
			goto out_notify;
		}
	} else if (chg->vbat_mv < N770_V_PRECHARGE_MV) {
		/*
		 * Shared VBAT rail: regulate NET battery current to gentle trickle
		 * without clamping PWM below system load (which causes brownout).
		 */
		chg->state = CHG_PRECHARGE;
		if (curr < 0 && chg->pwm < chg->max_pwm)
			chg->pwm = min(chg->max_pwm, chg->pwm + 8);
		else if (curr < N770_CURR_TARGET_PRECHG - 15 && chg->pwm < chg->max_pwm)
			chg->pwm = min(chg->max_pwm, chg->pwm + 2);
		else if (curr > N770_CURR_TARGET_PRECHG + 25 && chg->pwm > 4)
			chg->pwm -= 3;
	} else {
		int target = (chg->vbat_mv >= N770_V_TAPER_START_MV) ?
			     N770_CURR_TARGET_TAPER : N770_CURR_TARGET_CC;
		unsigned int cap_pwm = chg->max_pwm;

		chg->state = CHG_CC;
		if (curr < 0 && chg->pwm < cap_pwm)
			chg->pwm = min(cap_pwm, chg->pwm + 8);
		else if (curr < target - 20 && chg->pwm < cap_pwm)
			chg->pwm = min(cap_pwm, chg->pwm + 3);
		else if (curr > target + 25 && chg->pwm > 4)
			chg->pwm -= 3;
	}

	retu_write(chg->tahvo, TAHVO_REG_CHGCURR, chg->pwm & 0xff);

out_notify:
	if (chg->chg_present != prev_chg_present) {
		if (chg->psy_ac)
			power_supply_changed(chg->psy_ac);
		if (chg->psy_bat)
			power_supply_changed(chg->psy_bat);
	}
out_resched:
	mutex_unlock(&chg->lock);
	schedule_delayed_work(&chg->work, msecs_to_jiffies(poll_ms));
}

static int n770_bat_get_prop(struct power_supply *psy,
			     enum power_supply_property psp,
			     union power_supply_propval *val)
{
	struct n770_chg *chg = power_supply_get_drvdata(psy);

	mutex_lock(&chg->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		switch (chg->state) {
		case CHG_PRECHARGE:
		case CHG_CC:
		case CHG_CV:
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
			break;
		case CHG_FULL:
			val->intval = POWER_SUPPLY_STATUS_FULL;
			break;
		default:
			val->intval = chg->chg_present ?
				      POWER_SUPPLY_STATUS_NOT_CHARGING :
				      POWER_SUPPLY_STATUS_DISCHARGING;
			break;
		}
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = chg->bat_present ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = chg->vbat_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = 4200000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = 3350000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = chg->raw_curr * 1000;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = chg->cap_pct;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = chg->temp_dc;
		break;
	default:
		mutex_unlock(&chg->lock);
		return -EINVAL;
	}
	mutex_unlock(&chg->lock);
	return 0;
}

static enum power_supply_property n770_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc n770_bat_desc = {
	.name = "n770-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = n770_bat_props,
	.num_properties = ARRAY_SIZE(n770_bat_props),
	.get_property = n770_bat_get_prop,
};

static int n770_ac_get_prop(struct power_supply *psy,
			    enum power_supply_property psp,
			    union power_supply_propval *val)
{
	struct n770_chg *chg = power_supply_get_drvdata(psy);

	mutex_lock(&chg->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = chg->chg_present ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = chg->vchg_mv * 1000;
		break;
	default:
		mutex_unlock(&chg->lock);
		return -EINVAL;
	}
	mutex_unlock(&chg->lock);
	return 0;
}

static enum power_supply_property n770_ac_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

static const struct power_supply_desc n770_ac_desc = {
	.name = "n770-charger",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = n770_ac_props,
	.num_properties = ARRAY_SIZE(n770_ac_props),
	.get_property = n770_ac_get_prop,
};

/* Sysfs diagnostics & runtime control */
static ssize_t charge_enable_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_chg ? g_chg->charge_enable : 0);
}

static ssize_t charge_enable_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	bool en;
	int ret;

	if (!g_chg)
		return -ENODEV;
	ret = kstrtobool(buf, &en);
	if (ret)
		return ret;
	mutex_lock(&g_chg->lock);
	g_chg->charge_enable = en;
	if (!en) {
		n770_hw_stop_charging(g_chg);
		g_chg->state = CHG_IDLE;
	}
	mutex_unlock(&g_chg->lock);
	mod_delayed_work(system_wq, &g_chg->work, 0);
	return count;
}
static DEVICE_ATTR_RW(charge_enable);

static ssize_t max_pwm_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", g_chg ? g_chg->max_pwm : 0);
}

static ssize_t max_pwm_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned int val;
	int ret;

	if (!g_chg)
		return -ENODEV;
	ret = kstrtouint(buf, 0, &val);
	if (ret || val > 0xff)
		return -EINVAL;
	mutex_lock(&g_chg->lock);
	g_chg->max_pwm = val;
	mutex_unlock(&g_chg->lock);
	return count;
}
static DEVICE_ATTR_RW(max_pwm);

static ssize_t debug_show(struct device *dev,
			  struct device_attribute *attr, char *buf)
{
	ssize_t len;

	if (!g_chg)
		return -ENODEV;
	mutex_lock(&g_chg->lock);
	len = sysfs_emit(buf,
			 "state=%s en=%d pwm=0x%02x/0x%02x status=0x%04x "
			 "bat=%d chg=%d vbat=%dmV(raw=%d) vchg=%dmV(raw=%d) "
			 "curr=%d temp=%d(raw=%d) bsi=%d gnd=%d pct=%d%%\n",
			 n770_state_name(g_chg->state), g_chg->charge_enable,
			 g_chg->pwm, g_chg->max_pwm, g_chg->retu_status,
			 g_chg->bat_present, g_chg->chg_present,
			 g_chg->vbat_mv, g_chg->raw_vbat,
			 g_chg->vchg_mv, g_chg->raw_vchg,
			 g_chg->raw_curr, g_chg->temp_dc, g_chg->raw_temp,
			 g_chg->raw_bsi, g_chg->raw_gnd, g_chg->cap_pct);
	mutex_unlock(&g_chg->lock);
	return len;
}
static DEVICE_ATTR_RO(debug);

static ssize_t backlight_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	int val;

	if (!g_chg)
		return -ENODEV;
	val = retu_read(g_chg->tahvo, TAHVO_REG_LEDPWM);
	if (val < 0)
		return val;
	return sysfs_emit(buf, "%d\n", val & 0x7f);
}

static ssize_t backlight_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	unsigned int val;
	int ret;

	if (!g_chg)
		return -ENODEV;
	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	if (val > TAHVO_LEDPWM_MAX)
		val = TAHVO_LEDPWM_MAX;
	ret = retu_write(g_chg->tahvo, TAHVO_REG_LEDPWM, val);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_RW(backlight);

static struct attribute *n770_chg_attrs[] = {
	&dev_attr_charge_enable.attr,
	&dev_attr_max_pwm.attr,
	&dev_attr_backlight.attr,
	&dev_attr_debug.attr,
	NULL,
};
ATTRIBUTE_GROUPS(n770_chg);

static int n770_reboot_notify(struct notifier_block *nb,
			      unsigned long action, void *data)
{
	struct n770_chg *chg = container_of(nb, struct n770_chg, reboot_nb);

	cancel_delayed_work_sync(&chg->work);
	mutex_lock(&chg->lock);
	n770_hw_stop_charging(chg);
	mutex_unlock(&chg->lock);
	return NOTIFY_DONE;
}

static int n770_try_init_locked(void)
{
	struct power_supply_config psy_cfg = {};
	struct n770_chg *chg;
	int asicr, ret;

	if (!g_retu_dev || !g_tahvo_dev || !g_tahvo_pdev || g_chg)
		return 0;

	chg = kzalloc(sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->dev = g_tahvo_pdev;
	chg->retu = g_retu_dev;
	chg->tahvo = g_tahvo_dev;
	chg->charge_enable = true;
	chg->max_pwm = N770_PWM_DEFAULT_MAX;
	mutex_init(&chg->lock);
	INIT_DELAYED_WORK(&chg->work, n770_chg_work);

	asicr = retu_read(chg->retu, RETU_REG_ASICR);
	chg->is_vilma = (asicr >= 0) && !!(asicr & RETU_REG_ASICR_VILMA);

	/* Ensure clean initial hardware state */
	retu_write(chg->retu, RETU_REG_ADCSCR, 0);
	n770_hw_stop_charging(chg);

	g_chg = chg;

	psy_cfg.drv_data = chg;
	chg->psy_bat = power_supply_register(chg->dev, &n770_bat_desc, &psy_cfg);
	if (IS_ERR(chg->psy_bat)) {
		ret = PTR_ERR(chg->psy_bat);
		chg->psy_bat = NULL;
		goto err_free;
	}

	chg->psy_ac = power_supply_register(chg->dev, &n770_ac_desc, &psy_cfg);
	if (IS_ERR(chg->psy_ac)) {
		ret = PTR_ERR(chg->psy_ac);
		chg->psy_ac = NULL;
		goto err_unreg_bat;
	}

	ret = sysfs_create_groups(&chg->dev->kobj, n770_chg_groups);
	if (ret)
		dev_warn(chg->dev, "sysfs group create failed: %d\n", ret);

	chg->reboot_nb.notifier_call = n770_reboot_notify;
	register_reboot_notifier(&chg->reboot_nb);

	dev_info(chg->dev,
		 "Nokia 770 Retu/Tahvo charger initialized (max_pwm=0x%02x, cv=%dmV)\n",
		 chg->max_pwm, N770_V_CV_TARGET_MV);

	schedule_delayed_work(&chg->work, msecs_to_jiffies(500));
	return 0;

err_unreg_bat:
	power_supply_unregister(chg->psy_bat);
err_free:
	g_chg = NULL;
	kfree(chg);
	return ret;
}

static void n770_teardown_locked(void)
{
	if (!g_chg)
		return;

	unregister_reboot_notifier(&g_chg->reboot_nb);
	cancel_delayed_work_sync(&g_chg->work);
	mutex_lock(&g_chg->lock);
	n770_hw_stop_charging(g_chg);
	mutex_unlock(&g_chg->lock);
	sysfs_remove_groups(&g_chg->dev->kobj, n770_chg_groups);
	if (g_chg->psy_ac)
		power_supply_unregister(g_chg->psy_ac);
	if (g_chg->psy_bat)
		power_supply_unregister(g_chg->psy_bat);
	kfree(g_chg);
	g_chg = NULL;
}

static int n770_retu_probe(struct platform_device *pdev)
{
	int ret;

	mutex_lock(&n770_bind_lock);
	g_retu_dev = dev_get_drvdata(pdev->dev.parent);
	ret = n770_try_init_locked();
	mutex_unlock(&n770_bind_lock);
	return ret;
}

static void n770_retu_remove(struct platform_device *pdev)
{
	mutex_lock(&n770_bind_lock);
	n770_teardown_locked();
	g_retu_dev = NULL;
	mutex_unlock(&n770_bind_lock);
}

static int n770_tahvo_probe(struct platform_device *pdev)
{
	int ret;

	mutex_lock(&n770_bind_lock);
	g_tahvo_dev = dev_get_drvdata(pdev->dev.parent);
	g_tahvo_pdev = &pdev->dev;
	ret = n770_try_init_locked();
	mutex_unlock(&n770_bind_lock);
	return ret;
}

static void n770_tahvo_remove(struct platform_device *pdev)
{
	mutex_lock(&n770_bind_lock);
	n770_teardown_locked();
	g_tahvo_dev = NULL;
	g_tahvo_pdev = NULL;
	mutex_unlock(&n770_bind_lock);
}

static void n770_tahvo_shutdown(struct platform_device *pdev)
{
	mutex_lock(&n770_bind_lock);
	if (g_chg) {
		cancel_delayed_work_sync(&g_chg->work);
		mutex_lock(&g_chg->lock);
		n770_hw_stop_charging(g_chg);
		mutex_unlock(&g_chg->lock);
	}
	mutex_unlock(&n770_bind_lock);
}

static struct platform_driver n770_retu_chg_driver = {
	.probe		= n770_retu_probe,
	.remove		= n770_retu_remove,
	.driver		= {
		.name	= "retu-n770-charger",
	},
};

static struct platform_driver n770_tahvo_chg_driver = {
	.probe		= n770_tahvo_probe,
	.remove		= n770_tahvo_remove,
	.shutdown	= n770_tahvo_shutdown,
	.driver		= {
		.name	= "tahvo-n770-charger",
	},
};

static int __init n770_charger_init(void)
{
	int ret;

	ret = platform_driver_register(&n770_retu_chg_driver);
	if (ret)
		return ret;
	ret = platform_driver_register(&n770_tahvo_chg_driver);
	if (ret) {
		platform_driver_unregister(&n770_retu_chg_driver);
		return ret;
	}
	return 0;
}

static void __exit n770_charger_exit(void)
{
	platform_driver_unregister(&n770_tahvo_chg_driver);
	platform_driver_unregister(&n770_retu_chg_driver);
}

module_init(n770_charger_init);
module_exit(n770_charger_exit);

MODULE_DESCRIPTION("Nokia 770 Retu/Tahvo Battery Monitor and Safe Li-Ion Charger");
MODULE_LICENSE("GPL");
