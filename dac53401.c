// SPDX-License-Identifier: GPL-2.0
// TI DAC53401 I2C DAC as an IIO device
// Author: ChatGPT (for Nash)
// Notes:
// - 10-bit DAC (DAC53401); 8-bit DAC43401 would work if N=8.
// - I2C register map uses 8-bit addresses, 16-bit values (MSB first).
// - Minimal feature set: RAW write/read, SCALE, powerdown, reference select.
//
// Datasheet refs: register addresses & fields (GENERAL_CONFIG D1h, TRIGGER D3h,
// DAC_DATA 10h, MARGIN regs 25h/26h; REF_EN, DAC_SPAN, DAC_PDN, NVM_PROG etc.). :contentReference[oaicite:1]{index=1}

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/regmap.h>
#include <linux/of.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/bitfield.h>
#include <linux/mutex.h>

#define DAC53401_REG_STATUS          0xD0 /* contains *_BUSY, CRC alarms */
#define DAC53401_REG_GENERAL_CONFIG  0xD1 /* REF_EN, DAC_SPAN, DAC_PDN, SLEW, etc. */
#define   DAC53401_REF_EN            BIT(2)
#define   DAC53401_SPAN_MASK         GENMASK(1,0) /* actually in [1:0] per table */
#define   DAC53401_PDN_MASK          GENMASK(4,3)
#define     DAC53401_PDN_NORMAL      (0x0 << 3)
#define     DAC53401_PDN_10K_GND     (0x1 << 3) /* power-up mode option */
#define DAC53401_REG_MED_ALARM_CFG   0xD2
#define DAC53401_REG_TRIGGER         0xD3 /* NVM_PROG, NVM_RELOAD, START_FUNC_GEN */
#define   DAC53401_NVM_PROG          BIT(0) /* position per table; device auto-clear */
#define   DAC53401_NVM_RELOAD        BIT(1)
#define DAC53401_REG_DAC_DATA        0x10 /* bits [11:2] used for code per datasheet */
#define DAC53401_REG_MARGIN_HIGH     0x25
#define DAC53401_REG_MARGIN_LOW      0x26

/* STATUS bits (busy) */
#define DAC53401_STATUS_DAC_UPDATE_BUSY BIT(0)
#define DAC53401_STATUS_NVM_BUSY        BIT(1)

/* Resolution (compile-time default; override via DT "ti,resolution-bits") */
#define DAC53401_DEFAULT_RESOLUTION 10

/* Internal reference */
#define DAC53401_INTREF_MV 1210

struct dac53401_state {
	struct regmap *regmap;
	struct mutex lock; /* serialize writes */
	u32 vdd_supply_uv; /* optional; if 0 => unknown */
	bool use_internal_ref;
	/* Gain when using internal reference: allowed {1500, 2000, 3000, 4000} mV/V equivalently {3/2,2,3,4}. */
	u32 intref_gain_num; /* numerator */
	u32 intref_gain_den; /* denominator */
	u8  n_bits;          /* 8 or 10 */
	/* cache last raw to allow readback without I2C if desired */
	u16 last_code;
};

static const struct regmap_config dac53401_regmap_cfg = {
	.reg_bits = 8,
	.val_bits = 16,
	/* TI docs typically show MSB first; use big-endian format. Adjust if needed for your silicon rev. */
	.val_format_endian = REGMAP_ENDIAN_BIG,
	.max_register = 0xFF,
};

static int dac53401_wait_ready(struct dac53401_state *st)
{
	unsigned int v;
	int ret;
	/* Poll STATUS for BUSY bits to go 0 */
	ret = regmap_read_poll_timeout(st->regmap, DAC53401_REG_STATUS, v,
		!(v & (DAC53401_STATUS_DAC_UPDATE_BUSY | DAC53401_STATUS_NVM_BUSY)),
		1000, 100000); /* 1ms sleep, 100ms timeout */
	return ret;
}

static int dac53401_set_powerdown(struct dac53401_state *st, bool pdn_10k_gnd)
{
	unsigned int val;
	int ret;

	ret = dac53401_wait_ready(st);
	if (ret)
		return ret;

	ret = regmap_read(st->regmap, DAC53401_REG_GENERAL_CONFIG, &val);
	if (ret) return ret;

	val &= ~DAC53401_PDN_MASK;
	val |= pdn_10k_gnd ? DAC53401_PDN_10K_GND : DAC53401_PDN_NORMAL;

	return regmap_write(st->regmap, DAC53401_REG_GENERAL_CONFIG, val);
}

static int dac53401_update_ref(struct dac53401_state *st)
{
	unsigned int val;
	int ret = regmap_read(st->regmap, DAC53401_REG_GENERAL_CONFIG, &val);
	if (ret) return ret;

	/* REF_EN bit; SPAN in [1:0]. For internal ref, set REF_EN and SPAN by gain. */
	if (st->use_internal_ref) {
		u32 span_sel = 0; /* 0->1.5x, 1->2x, 2->3x, 3->4x (per datasheet table). :contentReference[oaicite:2]{index=2} */
		if (st->intref_gain_num == 3 && st->intref_gain_den == 2) span_sel = 0;
		else if (st->intref_gain_num == 2 && st->intref_gain_den == 1) span_sel = 1;
		else if (st->intref_gain_num == 3 && st->intref_gain_den == 1) span_sel = 2;
		else /* default to 4x */ span_sel = 3;

		val |= DAC53401_REF_EN;
		val &= ~DAC53401_SPAN_MASK;
		val |= span_sel;
	} else {
		val &= ~DAC53401_REF_EN;
	}

	return regmap_write(st->regmap, DAC53401_REG_GENERAL_CONFIG, val);
}

static int dac53401_write_raw(struct iio_dev *indio_dev,
			      struct iio_chan_spec const *chan,
			      int val, int val2, long mask)
{
	struct dac53401_state *st = iio_priv(indio_dev);
	int ret;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	if (val < 0 || val >= (1 << st->n_bits))
		return -EINVAL;

	mutex_lock(&st->lock);

	ret = dac53401_wait_ready(st);
	if (ret)
		goto out;

	/* Per datasheet, DAC_DATA is bits [11:2] => left-align N-bit code into [11:2]. :contentReference[oaicite:3]{index=3} */
	u16 regval = (u16)(val << (12 - st->n_bits)); /* goes into bits 11: (12-N) */
	regval <<= 2; /* shift into [11:2] field */
	ret = regmap_write(st->regmap, DAC53401_REG_DAC_DATA, regval);
	if (!ret)
		st->last_code = val;

out:
	mutex_unlock(&st->lock);
	return ret ? ret : 0;
}

static int dac53401_read_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2, long mask)
{
	struct dac53401_state *st = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_RAW: {
		unsigned int regv;
		int ret = regmap_read(st->regmap, DAC53401_REG_DAC_DATA, &regv);
		if (ret) {
			/* Fallback to cached */
			*val = st->last_code;
			return IIO_VAL_INT;
		}
		regv >>= 2; /* align down from [11:2] */
		regv &= (BIT(12) - 1);
		*val = regv >> (12 - st->n_bits);
		return IIO_VAL_INT;
	}
	case IIO_CHAN_INFO_SCALE:
		/*
		 * scale (in volts): Vref / (2^N - 1)
		 * Use internal 1.21V * gain if REF_EN; else VDD (unknown -> expose µV if provided).
		 */
		if (st->use_internal_ref) {
			/* scale = (1.21 * gain_num/gain_den) / (2^N - 1) */
			*val = DAC53401_INTREF_MV * st->intref_gain_num;
			*val2 = (st->intref_gain_den * (BIT(st->n_bits) - 1));
			return IIO_VAL_FRACTIONAL;
		} else if (st->vdd_supply_uv) {
			/* convert µV to mV to keep values small */
			*val = st->vdd_supply_uv / 1000;
			*val2 = (BIT(st->n_bits) - 1);
			return IIO_VAL_FRACTIONAL;
		} else {
			/* Unknown VDD -> return zero to signal "query via DT supply for exact scale" */
			*val = 0; *val2 = 1;
			return IIO_VAL_FRACTIONAL;
		}
	default:
		return -EINVAL;
	}
}

/* out_voltage0_powerdown attribute (0=normal, 1=10k-to-GND) */
static ssize_t out_voltage0_powerdown_show(struct device *dev,
					   struct device_attribute *attr, char *buf)
{
	struct iio_dev *indio = dev_to_iio_dev(dev);
	struct dac53401_state *st = iio_priv(indio);
	unsigned int v;
	int ret = regmap_read(st->regmap, DAC53401_REG_GENERAL_CONFIG, &v);
	if (ret) return ret;
	return sysfs_emit(buf, "%d\n", !!(v & DAC53401_PDN_MASK));
}

static ssize_t out_voltage0_powerdown_store(struct device *dev,
					    struct device_attribute *attr,
					    const char *buf, size_t len)
{
	struct iio_dev *indio = dev_to_iio_dev(dev);
	struct dac53401_state *st = iio_priv(indio);
	bool pd;
	int ret = kstrtobool(buf, &pd);
	if (ret) return ret;
	ret = dac53401_set_powerdown(st, pd);
	return ret ? ret : len;
}

static IIO_DEVICE_ATTR(out_voltage0_powerdown, 0644,
		       out_voltage0_powerdown_show,
		       out_voltage0_powerdown_store, 0);

/* Optional NVM program trigger to persist config (use carefully). */
static ssize_t nvm_program_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t len)
{
	struct iio_dev *indio = dev_to_iio_dev(dev);
	struct dac53401_state *st = iio_priv(indio);
	bool go;
	int ret = kstrtobool(buf, &go);
	if (ret || !go)
		return ret ? ret : len;

	mutex_lock(&st->lock);
	ret = dac53401_wait_ready(st);
	if (!ret)
		ret = regmap_write(st->regmap, DAC53401_REG_TRIGGER, DAC53401_NVM_PROG);
	mutex_unlock(&st->lock);
	return ret ? ret : len;
}

static IIO_DEVICE_ATTR_WO(nvm_program);

static struct attribute *dac53401_attrs[] = {
	&iio_dev_attr_out_voltage0_powerdown.dev_attr.attr,
	&iio_dev_attr_nvm_program.dev_attr.attr,
	NULL,
};
static const struct attribute_group dac53401_attr_group = {
	.attrs = dac53401_attrs,
};

static const struct iio_chan_spec dac53401_channels[] = {
	{
		.type = IIO_VOLTAGE,
		.indexed = 1,
		.output = 1,
		.channel = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) | BIT(IIO_CHAN_INFO_SCALE),
	},
};

static const struct iio_info dac53401_iio_info = {
	.read_raw  = dac53401_read_raw,
	.write_raw = dac53401_write_raw,
	.attrs     = &dac53401_attr_group,
};

static int dac53401_probe(struct i2c_client *client)
{
	struct iio_dev *indio;
	struct dac53401_state *st;
	u32 tmp;
	int ret;

	indio = devm_iio_device_alloc(&client->dev, sizeof(*st));
	if (!indio) return -ENOMEM;

	st = iio_priv(indio);
	mutex_init(&st->lock);

	st->regmap = devm_regmap_init_i2c(client, &dac53401_regmap_cfg);
	if (IS_ERR(st->regmap))
		return PTR_ERR(st->regmap);

	/* DT params */
	st->n_bits = DAC53401_DEFAULT_RESOLUTION;
	if (!of_property_read_u32(client->dev.of_node, "ti,resolution-bits", &tmp))
		st->n_bits = tmp;

	st->use_internal_ref = of_property_read_bool(client->dev.of_node, "ti,use-internal-ref");
	/* gain selection for internal reference */
	st->intref_gain_num = 3; st->intref_gain_den = 2; /* default 1.5x per datasheet options. :contentReference[oaicite:4]{index=4} */
	if (!of_property_read_u32(client->dev.of_node, "ti,intref-gain-x100", &tmp)) {
		/* Pass 150, 200, 300, 400 => map to ratio */
		switch (tmp) {
		case 150: st->intref_gain_num=3; st->intref_gain_den=2; break;
		case 200: st->intref_gain_num=2; st->intref_gain_den=1; break;
		case 300: st->intref_gain_num=3; st->intref_gain_den=1; break;
		case 400: st->intref_gain_num=4; st->intref_gain_den=1; break;
		default: dev_warn(&client->dev, "Unsupported intref gain, using 1.5x\n");
		}
	}

	/* Optional fixed VDD (µV) to compute SCALE when using VDD as ref */
	if (!of_property_read_u32(client->dev.of_node, "ti,vdd-supply-uv", &tmp))
		st->vdd_supply_uv = tmp;

	ret = dac53401_update_ref(st);
	if (ret) return ret;

	/* Set default power state (normal) */
	ret = dac53401_set_powerdown(st, false);
	if (ret) return ret;

	indio->name = "dac53401";
	indio->modes = INDIO_DIRECT_MODE;
	indio->info  = &dac53401_iio_info;
	indio->channels = dac53401_channels;
	indio->num_channels = ARRAY_SIZE(dac53401_channels);

	return devm_iio_device_register(&client->dev, indio);
}

static const struct of_device_id dac53401_of_match[] = {
	{ .compatible = "ti,dac53401" },
	{ .compatible = "ti,dac43401" },
	{}
};
MODULE_DEVICE_TABLE(of, dac53401_of_match);

static const struct i2c_device_id dac53401_i2c_id[] = {
	{ "dac53401", 0 },
	{ "dac43401", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, dac53401_i2c_id);

static struct i2c_driver dac53401_driver = {
	.driver = {
		.name = "dac53401",
		.of_match_table = dac53401_of_match,
	},
	.probe = dac53401_probe,
	.id_table = dac53401_i2c_id,
};
module_i2c_driver(dac53401_driver);

MODULE_DESCRIPTION("TI DAC53401 I2C DAC (IIO)");
MODULE_AUTHOR("Nash Reilly <cushychicken@gmail.com>");
MODULE_LICENSE("GPL");