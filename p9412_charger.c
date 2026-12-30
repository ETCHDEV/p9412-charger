// SPDX-License-Identifier: GPL-2.0-only
/*
 * Renesas (IDT) P9412 wireless power receiver
 *
 * Receives power from a Qi pad and hands it to a battery charger, which looks
 * at ONLINE and CURRENT_MAX of the power supply registered here. The charger
 * writes ONLINE to switch the receiver off while it uses another input, and
 * CURRENT_MAX to go back to the start when the load was gone.
 *
 * Based on the driver by H0R1Z0N for the Pixel 7 Pro. The registers and the
 * order of the steps follow Google's p9221_charger driver.
 *
 * The chip lives on what it receives: without a pad it does not answer, and it
 * forgets all settings when the pad is gone. Left out on purpose are charging
 * other devices, the proprietary high power modes, and everything that writes
 * the memory of the chip.
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <linux/workqueue.h>

/* 16 bits, little endian, if not noted otherwise */
#define P9412_REG_CHIP_ID		0x00
#define P9412_REG_STATUS		0x34
#define P9412_REG_INT			0x36
#define P9412_REG_INT_ENABLE		0x38
#define P9412_REG_INT_CLEAR		0x3a
#define   P9412_INT_VOUT		BIT(7)
#define   P9412_INT_VRECT		BIT(6)
#define   P9412_INT_OVER_VOLTAGE	BIT(4)
#define   P9412_INT_OVER_CURRENT	BIT(3)
#define   P9412_INT_OVER_TEMP		BIT(2)
#define P9412_REG_END_POWER		0x3f	/* 8 bits */
#define   P9412_END_OVER_TEMP		0x03
#define   P9412_END_OVER_VOLTAGE	0x04
#define   P9412_END_OVER_CURRENT	0x05
#define P9412_REG_VOUT			0x42	/* mV */
#define P9412_REG_IOUT			0x44	/* mA */
#define P9412_REG_DIE_TEMP		0x46	/* degrees Celsius */
#define P9412_REG_MODE			0x4c	/* 8 bits */
#define   P9412_MODE_BPP		1
#define   P9412_MODE_EPP		2
#define P9412_REG_COMMAND		0x4e	/* 0 when done */
#define   P9412_COMMAND_CLEAR_INT	BIT(5)
#define   P9412_COMMAND_END_POWER	BIT(3)
#define P9412_REG_VOUT_SET		0x6c	/* 10 mV */
#define P9412_REG_FOD			0x70	/* 16 x 8 bits */
#define P9412_REG_Q_FACTOR		0x83	/* 8 bits */
#define P9412_REG_NEG_POWER		0x89	/* 8 bits, 500 mW */
#define P9412_REG_MAX			0x1ff

#define P9412_CHIP_ID			0x9412
#define P9412_FOD_LEN			16

#define P9412_INT_USED			(P9412_INT_VOUT | P9412_INT_VRECT | \
					 P9412_INT_OVER_CURRENT | P9412_INT_OVER_TEMP)

/* What the charger may draw, on purpose below what the chip can do */
#define P9412_MAX_UA			700000
#define P9412_MAX_MW			5000
/* The pad cannot tell a coin from the phone without the values of the board */
#define P9412_NO_FOD_UA			500000

/* A sudden load can end the transfer, so raise the current slowly */
#define P9412_START_UA			125000
#define P9412_STEP_UA			100000
#define P9412_STEP_MS			500

/* The values for EPP are for the higher voltages of that profile only */
#define P9412_EPP_FOD_MV		5500

/* So often may a pad be overloaded, each time with less */
#define P9412_MAX_TRIPS			3

#define P9412_MAX_VOUT_MV		14000
#define P9412_MAX_DIE_TEMP		80
/* How long the receiver stays off after one of its limits */
#define P9412_FAULT_MS			60000

#define P9412_POLL_MS			2000
/* The pad is gone if the chip does not answer for this long */
#define P9412_MISSING_MS		500
#define P9412_POWER_ON_MS		100
#define P9412_ID_TRIES			3
#define P9412_COMMAND_TRIES		5
#define P9412_END_POWER_TRIES		3
#define P9412_IRQ_MAX_PAUSE_MS		1000

struct p9412 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *enable_gpio;
	struct power_supply *psy;
	struct delayed_work work;
	int irq;
	u8 fod_bpp[P9412_FOD_LEN];
	u8 fod_epp[P9412_FOD_LEN];
	bool has_fod_bpp;
	bool has_fod_epp;
	u8 q_factor;
	bool blocked;		/* the charger uses another input */
	bool restart;		/* the charger wants to start again with less */
	int icl_ua;		/* CURRENT_MAX, 0 while offline */

	struct mutex lock;	/* protects the chip and what follows */
	bool powered;
	bool identified;
	bool dead;		/* another chip, never touch it again */
	bool paused;		/* after a fault, until resume_at */
	unsigned long resume_at;
	bool missing;		/* no answer since missing_since */
	unsigned long missing_since;
	unsigned long next_step;	/* the current stays until then */
	int ceiling_ua;		/* after an over-current, 0 without one */
	unsigned int trips;	/* how often that happened with this pad */
	unsigned int irq_errors;
	bool fod_failed;
};

/*
 * What the charger may draw once the ramp is over. The mode and the negotiated
 * power (in steps of 500 mW) are those of the chip.
 */
static int p9412_max_current(unsigned int mode, unsigned int neg_power,
			     unsigned int vout_mv, bool has_fod)
{
	unsigned int max_ma = P9412_NO_FOD_UA / 1000;
	unsigned int max_mw = P9412_MAX_MW;

	/* The output is not on yet */
	if (!vout_mv)
		return P9412_START_UA;

	if (has_fod && (mode == P9412_MODE_BPP || mode == P9412_MODE_EPP))
		max_ma = P9412_MAX_UA / 1000;

	/* Leave 10 % of what the pad promised for the losses */
	if (mode == P9412_MODE_EPP && neg_power)
		max_mw = min(max_mw, neg_power * 450);

	return min(max_ma, max_mw * 1000 / vout_mv) * 1000;
}

/* The next step on the way up, while less is always taken at once */
static int p9412_ramp_current(int now_ua, int max_ua)
{
	return min(max_ua, now_ua ? now_ua + P9412_STEP_UA : P9412_START_UA);
}

/* The most that is tried again after this much was too much */
static int p9412_trip_current(int now_ua)
{
	return max(now_ua - P9412_STEP_UA, P9412_START_UA);
}

static int p9412_read16(struct p9412 *chip, unsigned int reg, u16 *val)
{
	__le16 raw;
	int ret;

	ret = regmap_bulk_read(chip->regmap, reg, &raw, sizeof(raw));
	if (ret)
		return ret;

	*val = le16_to_cpu(raw);
	return 0;
}

static int p9412_write16(struct p9412 *chip, unsigned int reg, u16 val)
{
	__le16 raw = cpu_to_le16(val);

	return regmap_bulk_write(chip->regmap, reg, &raw, sizeof(raw));
}

static int p9412_command(struct p9412 *chip, u16 command)
{
	u16 busy;
	int i, ret;

	for (i = 0; i < P9412_COMMAND_TRIES; i++) {
		ret = p9412_read16(chip, P9412_REG_COMMAND, &busy);
		if (ret)
			return ret;
		if (!busy)
			return p9412_write16(chip, P9412_REG_COMMAND, command);
		msleep(25);
	}

	return -EBUSY;
}

/* The line stays low until the command, clearing the bits is not enough */
static int p9412_clear_interrupts(struct p9412 *chip, u16 mask)
{
	int ret;

	ret = p9412_write16(chip, P9412_REG_INT_CLEAR, mask);
	if (ret)
		return ret;

	return p9412_command(chip, P9412_COMMAND_CLEAR_INT);
}

/*
 * The charger can write a property at any time, and its request must not wait
 * for a later run that takes the place of the one it started.
 */
static void p9412_queue(struct p9412 *chip, unsigned long delay)
{
	mod_delayed_work(system_freezable_wq, &chip->work, delay);
	if (READ_ONCE(chip->blocked) || READ_ONCE(chip->restart))
		mod_delayed_work(system_freezable_wq, &chip->work, 0);
}

static void p9412_forget_pad(struct p9412 *chip)
{
	chip->missing = false;
	chip->ceiling_ua = 0;
	chip->trips = 0;
}

static void p9412_set_power(struct p9412 *chip, bool on)
{
	gpiod_set_value_cansleep(chip->enable_gpio, on);
	chip->powered = on;
	p9412_forget_pad(chip);
}

static void p9412_set_current(struct p9412 *chip, int icl_ua)
{
	if (chip->icl_ua == icl_ua)
		return;

	if (!chip->icl_ua || !icl_ua)
		dev_dbg(chip->dev, "%s\n", icl_ua ? "online" : "offline");

	WRITE_ONCE(chip->icl_ua, icl_ua);
	power_supply_changed(chip->psy);
}

/* Go back to the first step, if it is beyond that, and stay there for a while */
static void p9412_restart_ramp(struct p9412 *chip)
{
	if (chip->icl_ua > P9412_START_UA)
		p9412_set_current(chip, P9412_START_UA);
	chip->next_step = jiffies + msecs_to_jiffies(P9412_STEP_MS);
}

static void p9412_handle_restart(struct p9412 *chip)
{
	if (!READ_ONCE(chip->restart))
		return;

	p9412_restart_ramp(chip);
	/* Not before the current is lower, see p9412_get_property() */
	smp_store_release(&chip->restart, false);
}

/*
 * Nothing else is known about another chip, so do not even clear its interrupt.
 * But a chip that loses its power in the middle of a transfer also gives a wrong
 * id, with ones in the place of what is missing, so read it more than once.
 */
static int p9412_identify(struct p9412 *chip)
{
	u16 id, last = 0;
	int i, ret;

	if (chip->identified)
		return 0;

	for (i = 0; i < P9412_ID_TRIES; i++) {
		if (i)
			msleep(20);

		ret = p9412_read16(chip, P9412_REG_CHIP_ID, &id);
		if (ret)
			return ret;
		if (id == P9412_CHIP_ID) {
			chip->identified = true;
			return 0;
		}
		if (id == U16_MAX || (i && id != last))
			return -ENXIO;
		last = id;
	}

	dev_err(chip->dev, "Unknown chip %#06x, not used\n", id);
	chip->dead = true;
	disable_irq_nosync(chip->irq);
	p9412_set_power(chip, false);
	return -ENODEV;
}

/* Tells a value that is too high from one that was read while the pad left */
static bool p9412_has_power(struct p9412 *chip)
{
	u16 id;

	return !p9412_read16(chip, P9412_REG_CHIP_ID, &id) && id == P9412_CHIP_ID;
}

/* End the transfer and stay away from the pad for a while */
static void p9412_fault(struct p9412 *chip, u8 reason, const char *what, int val)
{
	u16 status;
	int i;

	dev_err(chip->dev, "Stopped: %s (%d)\n", what, val);

	/* The charger should not draw anything when the power goes away */
	p9412_set_current(chip, 0);

	/* The pad may miss one. No answer means that it has stopped. */
	for (i = 0; i < P9412_END_POWER_TRIES; i++) {
		if (regmap_write(chip->regmap, P9412_REG_END_POWER, reason) ||
		    p9412_command(chip, P9412_COMMAND_END_POWER))
			break;
		/* Time to send it once, but the charger still gets this voltage */
		if (reason == P9412_END_OVER_VOLTAGE) {
			msleep(50);
			break;
		}
		msleep(500);
		if (READ_ONCE(chip->blocked) ||
		    p9412_read16(chip, P9412_REG_STATUS, &status))
			break;
	}

	p9412_set_power(chip, false);
	chip->paused = true;
	chip->resume_at = jiffies + msecs_to_jiffies(P9412_FAULT_MS);
	p9412_queue(chip, msecs_to_jiffies(P9412_FAULT_MS));
}

/*
 * Start again, but do not go as far as before while the phone is on this pad.
 * Give up if that does not end it, or if it happens too often.
 */
static int p9412_over_current(struct p9412 *chip)
{
	u16 status;
	int ret;

	chip->ceiling_ua = p9412_trip_current(chip->icl_ua);
	chip->trips++;
	p9412_restart_ramp(chip);

	/* The charger needs a moment to follow, and the chip to notice */
	msleep(50);
	ret = p9412_clear_interrupts(chip, P9412_INT_OVER_CURRENT);
	if (ret)
		return ret;
	msleep(50);
	ret = p9412_read16(chip, P9412_REG_STATUS, &status);
	if (ret)
		return ret;

	if (chip->trips < P9412_MAX_TRIPS && !(status & P9412_INT_OVER_CURRENT))
		return 0;
	if (!p9412_has_power(chip))
		return -ENXIO;

	p9412_fault(chip, P9412_END_OVER_CURRENT, "over-current, times", chip->trips);
	return 0;
}

/*
 * The enabled interrupts tell if the chip lost its settings, which also happens
 * when the phone is lifted and put back between two polls. Set them last, so
 * that all of this is done again if a part of it failed.
 */
static int p9412_setup(struct p9412 *chip)
{
	u16 enabled;
	int ret;

	ret = p9412_read16(chip, P9412_REG_INT_ENABLE, &enabled);
	if (ret)
		return ret;
	if (enabled == P9412_INT_USED)
		return 0;

	/* Another pad may offer less */
	p9412_restart_ramp(chip);

	if (chip->q_factor) {
		ret = regmap_write(chip->regmap, P9412_REG_Q_FACTOR, chip->q_factor);
		if (ret)
			return ret;
	}

	ret = p9412_clear_interrupts(chip, U16_MAX);
	if (ret)
		return ret;

	return p9412_write16(chip, P9412_REG_INT_ENABLE, P9412_INT_USED);
}

/*
 * The chip reports the received power to the pad, corrected by these values of
 * the board, and the pad stops if too much of what it sends is missing. Return
 * whether the chip has them; if not, the next poll tries again.
 */
static bool p9412_set_fod(struct p9412 *chip, bool epp)
{
	const u8 *fod = epp ? chip->fod_epp : chip->fod_bpp;
	u8 now[P9412_FOD_LEN];

	if (epp ? !chip->has_fod_epp : !chip->has_fod_bpp)
		return false;

	if (!regmap_bulk_read(chip->regmap, P9412_REG_FOD, now, sizeof(now)) &&
	    !memcmp(now, fod, sizeof(now)))
		goto done;

	if (!regmap_bulk_write(chip->regmap, P9412_REG_FOD, fod, P9412_FOD_LEN) &&
	    !regmap_bulk_read(chip->regmap, P9412_REG_FOD, now, sizeof(now)) &&
	    !memcmp(now, fod, sizeof(now)))
		goto done;

	if (!chip->fod_failed)
		dev_warn(chip->dev, "Failed to set the FOD values, charging slowly\n");
	chip->fod_failed = true;
	return false;

done:
	chip->fod_failed = false;
	return true;
}

/*
 * Look at the pad once. Returns the current that the charger may draw, 0 without
 * a pad or after a fault, or an error if the chip does not answer.
 */
static int p9412_check(struct p9412 *chip, u16 events)
{
	unsigned int mode, neg_power = 0;
	u16 status, vout, vout_set, temp;
	bool too_hot;
	int ret;

	ret = p9412_identify(chip);
	if (ret)
		return ret;

	ret = p9412_read16(chip, P9412_REG_STATUS, &status);
	if (ret)
		return ret;
	if (!(status & P9412_INT_VRECT))
		return 0;

	ret = p9412_read16(chip, P9412_REG_DIE_TEMP, &temp);
	if (ret)
		return ret;
	ret = p9412_read16(chip, P9412_REG_VOUT, &vout);
	if (ret)
		return ret;

	events |= status;
	too_hot = (s16)temp >= P9412_MAX_DIE_TEMP || (events & P9412_INT_OVER_TEMP);
	if ((too_hot || vout > P9412_MAX_VOUT_MV || (events & P9412_INT_OVER_CURRENT)) &&
	    !p9412_has_power(chip))
		return -ENXIO;

	/* The voltage first, as this ends faster */
	if (vout > P9412_MAX_VOUT_MV) {
		p9412_fault(chip, P9412_END_OVER_VOLTAGE, "output voltage, mV", vout);
		return 0;
	}
	if (too_hot) {
		p9412_fault(chip, P9412_END_OVER_TEMP, "too hot, C", (s16)temp);
		return 0;
	}
	/* Not known to be reliable on this chip */
	if (status & P9412_INT_OVER_VOLTAGE)
		dev_warn_once(chip->dev, "Over-voltage reported at %u mV\n", vout);

	if (events & P9412_INT_OVER_CURRENT) {
		ret = p9412_over_current(chip);
		if (ret || chip->paused)
			return ret;
	}

	ret = p9412_setup(chip);
	if (ret)
		return ret;

	/* EPP is negotiated some time after the start as BPP */
	ret = regmap_read(chip->regmap, P9412_REG_MODE, &mode);
	if (ret)
		return ret;
	ret = p9412_read16(chip, P9412_REG_VOUT_SET, &vout_set);
	if (ret)
		return ret;
	if (mode == P9412_MODE_EPP) {
		ret = regmap_read(chip->regmap, P9412_REG_NEG_POWER, &neg_power);
		if (ret)
			return ret;
	}

	return p9412_max_current(mode, neg_power, max(vout, vout_set * 10),
				 p9412_set_fod(chip, mode == P9412_MODE_EPP &&
					       vout_set * 10 > P9412_EPP_FOD_MV));
}

/* Also runs for every interrupt, so all times are measured, not counted */
static void p9412_update(struct p9412 *chip, u16 events)
{
	unsigned long now;
	int max_ua;

	max_ua = p9412_check(chip, events);
	if (chip->dead || chip->paused)
		return;

	now = jiffies;
	if (max_ua < 0) {
		/*
		 * There is no interrupt when the pad is gone, only no answer any
		 * more. One failed transfer can also have another reason.
		 */
		if (!chip->missing) {
			chip->missing = true;
			chip->missing_since = now;
		}
		if (time_before(now, chip->missing_since +
				     msecs_to_jiffies(P9412_MISSING_MS))) {
			p9412_queue(chip, msecs_to_jiffies(P9412_MISSING_MS));
			return;
		}
		max_ua = 0;
	}
	chip->missing = false;

	if (!max_ua) {
		/* The next pad comes with an interrupt */
		p9412_set_current(chip, 0);
		p9412_forget_pad(chip);
		return;
	}

	if (chip->ceiling_ua)
		max_ua = min(max_ua, chip->ceiling_ua);

	if (!chip->icl_ua || max_ua < chip->icl_ua ||
	    time_after_eq(now, chip->next_step)) {
		p9412_set_current(chip, p9412_ramp_current(chip->icl_ua, max_ua));
		chip->next_step = now + msecs_to_jiffies(P9412_STEP_MS);
	}

	p9412_queue(chip, max_ua > chip->icl_ua ? chip->next_step - now :
						  msecs_to_jiffies(P9412_POLL_MS));
}

static void p9412_work(struct work_struct *work)
{
	struct p9412 *chip = container_of(to_delayed_work(work), struct p9412, work);

	guard(mutex)(&chip->lock);

	if (chip->dead)
		return;

	p9412_handle_restart(chip);

	if (READ_ONCE(chip->blocked)) {
		p9412_set_current(chip, 0);
		p9412_set_power(chip, false);
		return;
	}

	if (chip->paused) {
		if (time_before(jiffies, chip->resume_at)) {
			p9412_queue(chip, chip->resume_at - jiffies);
			return;
		}
		chip->paused = false;
	}

	if (!chip->powered) {
		p9412_set_power(chip, true);
		p9412_queue(chip, msecs_to_jiffies(P9412_POWER_ON_MS));
		return;
	}

	p9412_update(chip, 0);
}

static irqreturn_t p9412_irq(int irq, void *data)
{
	struct p9412 *chip = data;
	unsigned int pause_ms = 0;
	u16 events = 0;
	int ret;

	scoped_guard(mutex, &chip->lock) {
		if (chip->dead)
			break;

		ret = p9412_identify(chip);
		if (!ret)
			ret = p9412_read16(chip, P9412_REG_INT, &events);
		if (!ret && events)
			ret = p9412_clear_interrupts(chip, events);

		if (!ret && events) {
			chip->irq_errors = 0;
		} else {
			chip->irq_errors = min(chip->irq_errors + 1, 7);
			pause_ms = min(10 << chip->irq_errors, P9412_IRQ_MAX_PAUSE_MS);
		}

		/* What was read counts, also if it could not be cleared */
		if (chip->powered && !chip->paused && !READ_ONCE(chip->blocked)) {
			p9412_handle_restart(chip);
			p9412_update(chip, events);
		}
	}

	/*
	 * The line is still low if nobody could clear the interrupt. It is
	 * masked until this returns, so do not come back at once.
	 */
	if (pause_ms)
		msleep(pause_ms);

	return IRQ_HANDLED;
}

static const enum power_supply_property p9412_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_TEMP,
};

static int p9412_get_property(struct power_supply *psy,
			      enum power_supply_property psp,
			      union power_supply_propval *val)
{
	struct p9412 *chip = power_supply_get_drvdata(psy);
	/* Before the current, which the work lowers before it clears this */
	bool restart = smp_load_acquire(&chip->restart);
	int icl_ua = READ_ONCE(chip->icl_ua);
	unsigned int reg;
	u16 raw;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = !!icl_ua;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = restart ? min(icl_ua, P9412_START_UA) : icl_ua;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		reg = P9412_REG_VOUT;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		reg = P9412_REG_IOUT;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		reg = P9412_REG_DIE_TEMP;
		break;
	default:
		return -EINVAL;
	}

	/* No answer is not an error, the pad can go away at any time */
	if (!icl_ua || p9412_read16(chip, reg, &raw))
		return -ENODATA;

	val->intval = psp == POWER_SUPPLY_PROP_TEMP ? (s16)raw * 10 : raw * 1000;
	return 0;
}

/* For the charger, which can hold locks that must not wait for the chip */
static int p9412_set_property(struct power_supply *psy,
			      enum power_supply_property psp,
			      const union power_supply_propval *val)
{
	struct p9412 *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		if (READ_ONCE(chip->blocked) == !val->intval)
			return 0;
		WRITE_ONCE(chip->blocked, !val->intval);
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		/* Only the first step, from there it goes up as with a new pad */
		if (val->intval != P9412_START_UA)
			return -EINVAL;
		if (READ_ONCE(chip->icl_ua) <= P9412_START_UA)
			return 0;
		WRITE_ONCE(chip->restart, true);
		break;
	default:
		return -EINVAL;
	}

	mod_delayed_work(system_freezable_wq, &chip->work, 0);
	return 0;
}

static const struct power_supply_desc p9412_desc = {
	.name = "p9412",
	.type = POWER_SUPPLY_TYPE_WIRELESS,
	.properties = p9412_props,
	.num_properties = ARRAY_SIZE(p9412_props),
	.get_property = p9412_get_property,
	.set_property = p9412_set_property,
	.no_thermal = true,	/* there is no temperature without a pad */
};

static const struct regmap_config p9412_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = P9412_REG_MAX,
};

/* Before the power supply is gone, which can start the work */
static void p9412_shutdown(void *data)
{
	struct p9412 *chip = data;

	disable_delayed_work_sync(&chip->work);
	WRITE_ONCE(chip->icl_ua, 0);
	p9412_set_power(chip, false);
}

static int p9412_read_fod(struct p9412 *chip, const char *name, u8 *fod, bool *has_fod)
{
	int ret;

	if (!device_property_present(chip->dev, name))
		return 0;

	ret = device_property_read_u8_array(chip->dev, name, fod, P9412_FOD_LEN);
	if (ret)
		return dev_err_probe(chip->dev, ret, "Failed to read %s\n", name);

	*has_fod = true;
	return 0;
}

static int p9412_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct device *dev = &client->dev;
	struct gpio_desc *dc_switch;
	struct p9412 *chip;
	int ret;

	chip = devm_kzalloc_obj(dev, *chip);
	if (!chip)
		return -ENOMEM;

	chip->dev = dev;
	chip->irq = client->irq;
	INIT_DELAYED_WORK(&chip->work, p9412_work);

	if (!chip->irq)
		return dev_err_probe(dev, -EINVAL, "Missing interrupt\n");

	ret = devm_mutex_init(dev, &chip->lock);
	if (ret)
		return ret;

	chip->regmap = devm_regmap_init_i2c(client, &p9412_regmap_config);
	if (IS_ERR(chip->regmap))
		return dev_err_probe(dev, PTR_ERR(chip->regmap),
				     "Failed to initialize regmap\n");

	ret = p9412_read_fod(chip, "idt,fod-bpp", chip->fod_bpp, &chip->has_fod_bpp);
	if (ret)
		return ret;

	ret = p9412_read_fod(chip, "idt,fod-epp", chip->fod_epp, &chip->has_fod_epp);
	if (ret)
		return ret;

	device_property_read_u8(dev, "idt,q-factor", &chip->q_factor);

	/*
	 * Connects the receiver to the battery side for the high power modes.
	 * Here that would feed the receiver from the battery, so keep it open.
	 */
	dc_switch = devm_gpiod_get_optional(dev, "dc-switch", GPIOD_OUT_LOW);
	if (IS_ERR(dc_switch))
		return dev_err_probe(dev, PTR_ERR(dc_switch),
				     "Failed to get the direct charge switch\n");

	/* The work turns it on */
	chip->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(chip->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(chip->enable_gpio),
				     "Failed to get the enable GPIO\n");

	psy_cfg.drv_data = chip;
	psy_cfg.fwnode = dev_fwnode(dev);

	/* The charger can start the work at once, and that needs the supply */
	scoped_guard(mutex, &chip->lock)
		chip->psy = devm_power_supply_register(dev, &p9412_desc, &psy_cfg);
	if (IS_ERR(chip->psy))
		return dev_err_probe(dev, PTR_ERR(chip->psy),
				     "Failed to register the power supply\n");

	ret = devm_add_action_or_reset(dev, p9412_shutdown, chip);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, chip->irq, NULL, p9412_irq,
					IRQF_ONESHOT, dev_name(dev), chip);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to request the interrupt\n");

	/* Not an error without an answer: there may be no pad */
	mod_delayed_work(system_freezable_wq, &chip->work, 0);

	return 0;
}

static const struct of_device_id p9412_of_match[] = {
	{ .compatible = "idt,p9412" },
	{ }
};
MODULE_DEVICE_TABLE(of, p9412_of_match);

static const struct i2c_device_id p9412_id[] = {
	{ .name = "p9412" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, p9412_id);

static struct i2c_driver p9412_driver = {
	.driver = {
		.name = "p9412",
		.of_match_table = p9412_of_match,
	},
	.probe = p9412_probe,
	.id_table = p9412_id,
};
module_i2c_driver(p9412_driver);

#if IS_ENABLED(CONFIG_CHARGER_P9412_KUNIT_TEST)
#include "p9412_charger_test.c"
#endif

MODULE_DESCRIPTION("Renesas P9412 wireless power receiver driver");
MODULE_LICENSE("GPL");
