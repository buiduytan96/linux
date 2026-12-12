// SPDX-License-Identifier: GPL-2.0-only
/*
 * Backlight driver for the Kinetic KTZ8866
 *
 * Copyright (C) 2022, 2023 Jianhua Lu <lujianhua000@gmail.com>
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/ktz8866.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>

#define DEFAULT_BRIGHTNESS 1500
#define MAX_BRIGHTNESS 2047
#define REG_MAX 0x15

/* reg */
#define DEVICE_ID 0x01
#define BL_CFG1 0x02
#define BL_CFG2 0x03
#define BL_BRT_LSB 0x04
#define BL_BRT_MSB 0x05
#define BL_EN 0x08
#define LCD_BIAS_CFG1 0x09
#define LCD_BIAS_CFG2 0x0A
#define LCD_BIAS_CFG3 0x0B
#define LCD_BOOST_CFG 0x0C
#define OUTP_CFG 0x0D
#define OUTN_CFG 0x0E
#define FLAG 0x0F
#define BL_OPTION1 0x10
#define BL_OPTION2 0x11
#define PWM2DIG_LSBs 0x12
#define PWM2DIG_MSBs 0x13
#define BL_DIMMING 0x14
#define PWM_RAMP_TIME 0x15

/* definition */
#define BL_EN_BIT BIT(6)
#define LCD_BIAS_EN 0x9F
#define PWM_HYST 0x5

#define CURRENT_SINKS_MASK GENMASK(5, 0)
#define LOWER_BYTE GENMASK(2, 0)
#define HIGHER_BYTE GENMASK(10, 3)

static const u8 ktz8866_restore_regs[] = {
	BL_CFG1,
	BL_CFG2,
	LCD_BIAS_CFG2,
	LCD_BIAS_CFG3,
	LCD_BOOST_CFG,
	OUTP_CFG,
	OUTN_CFG,
	BL_OPTION1,
	BL_OPTION2,
	BL_DIMMING,
	PWM_RAMP_TIME,
};

struct ktz8866_slave {
	struct i2c_client *client;
	struct regmap *regmap;
};

struct ktz8866 {
	struct i2c_client *client;
	struct regmap *regmap;
	struct gpio_desc *enable_gpio;
	struct gpio_desc *enp_gpio;
	struct gpio_desc *enn_gpio;
	struct ktz8866_slave *slave;
	struct mutex lock;
	bool led_on;
	bool led_state_valid;
	bool hw_enabled;
	bool bias_enabled;
	bool regs_saved;
	u8 saved_master[REG_MAX + 1];
	u8 saved_slave[REG_MAX + 1];
};

static DEFINE_MUTEX(ktz8866_priv_lock);
static struct ktz8866 *priv;

static const struct regmap_config ktz8866_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = REG_MAX,
};

static int ktz8866_write(struct ktz8866 *ktz, unsigned int reg,
			 unsigned int val)
{
	int ret, slave_ret = 0;

	ret = regmap_write(ktz->regmap, reg, val);

	if (ktz->slave)
		slave_ret = regmap_write(ktz->slave->regmap, reg, val);

	return ret ?: slave_ret;
}

static void ktz8866_ic_write_byte_dual(struct ktz8866 *ktz, unsigned int reg,
				       unsigned int val)
{
	regmap_write(ktz->regmap, reg, val);

	if (ktz->slave)
		regmap_write(ktz->slave->regmap, reg, val);
}

static void ktz8866_ic_write_byte_single(struct ktz8866 *ktz, unsigned int reg,
					 unsigned int val)
{
	regmap_write(ktz->regmap, reg, val);
}

static int ktz8866_update_bits(struct ktz8866 *ktz, unsigned int reg,
			       unsigned int mask, unsigned int val)
{
	int ret, slave_ret = 0;

	ret = regmap_update_bits(ktz->regmap, reg, mask, val);

	if (ktz->slave)
		slave_ret = regmap_update_bits(ktz->slave->regmap, reg, mask, val);

	return ret ?: slave_ret;
}

static void ktz8866_save_regs_locked(struct ktz8866 *ktz)
{
	unsigned int val;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(ktz8866_restore_regs); i++) {
		u8 reg = ktz8866_restore_regs[i];

		ret = regmap_read(ktz->regmap, reg, &val);
		if (ret)
			return;
		ktz->saved_master[reg] = val;

		if (ktz->slave) {
			ret = regmap_read(ktz->slave->regmap, reg, &val);
			if (ret)
				return;
			ktz->saved_slave[reg] = val;
		}
	}

	ktz->regs_saved = true;
}

static int ktz8866_restore_regs_locked(struct ktz8866 *ktz)
{
	int i, ret;

	if (!ktz->regs_saved)
		return 0;

	for (i = 0; i < ARRAY_SIZE(ktz8866_restore_regs); i++) {
		u8 reg = ktz8866_restore_regs[i];

		ret = regmap_write(ktz->regmap, reg, ktz->saved_master[reg]);
		if (ret)
			return ret;

		if (ktz->slave) {
			ret = regmap_write(ktz->slave->regmap, reg,
					   ktz->saved_slave[reg]);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static int ktz8866_hw_power_on_locked(struct ktz8866 *ktz)
{
	int ret;

	if (ktz->hw_enabled)
		return 0;

	if (ktz->enable_gpio) {
		gpiod_set_value_cansleep(ktz->enable_gpio, 1);
		usleep_range(2000, 3000);
	}

	ret = ktz8866_write(ktz, BL_EN, 0);
	if (ret)
		goto err_disable;

	ret = ktz8866_write(ktz, BL_BRT_LSB, 0);
	if (ret)
		goto err_disable;

	ret = ktz8866_write(ktz, BL_BRT_MSB, 0);
	if (ret)
		goto err_disable;

	ret = ktz8866_restore_regs_locked(ktz);
	if (ret)
		goto err_disable;

	ktz->hw_enabled = true;
	ktz->led_on = false;
	ktz->led_state_valid = true;

	return 0;

err_disable:
	if (ktz->enable_gpio)
		gpiod_set_value_cansleep(ktz->enable_gpio, 0);
	return ret;
}

static int ktz8866_bias_power_off_locked(struct ktz8866 *ktz);

static int ktz8866_bias_power_on_locked(struct ktz8866 *ktz)
{
	int ret;

	ret = ktz8866_hw_power_on_locked(ktz);
	if (ret)
		return ret;

	if (ktz->bias_enabled)
		return 0;

	/* Dual LCD Bias Power registers (+6.0V OUTP / -6.0V OUTN) */
	ret = ktz8866_write(ktz, LCD_BOOST_CFG, 0x30);
	if (ret)
		goto err_off;
	ret = ktz8866_write(ktz, OUTP_CFG, 0x28);
	if (ret)
		goto err_off;
	ret = ktz8866_write(ktz, OUTN_CFG, 0x28);
	if (ret)
		goto err_off;
	ret = ktz8866_write(ktz, LCD_BIAS_CFG1, LCD_BIAS_EN);
	if (ret)
		goto err_off;
	usleep_range(1000, 1500);

	if (ktz->enp_gpio) {
		gpiod_set_value_cansleep(ktz->enp_gpio, 1);
		usleep_range(2000, 3000);
	}

	if (ktz->enn_gpio) {
		gpiod_set_value_cansleep(ktz->enn_gpio, 1);
		usleep_range(5000, 6000);
	}

	ktz->bias_enabled = true;

	return 0;

err_off:
	ktz8866_bias_power_off_locked(ktz);
	return ret;
}

static int ktz8866_bias_power_off_locked(struct ktz8866 *ktz)
{
	if (!ktz->hw_enabled && !ktz->bias_enabled)
		return 0;

	if (ktz->hw_enabled) {
		ktz8866_write(ktz, BL_EN, 0);
		ktz8866_write(ktz, LCD_BIAS_CFG1, 0x00);
		usleep_range(1000, 1500);
	}

	/* Power down VSN (-6V) before VSP (+6V), then drop HW_EN (<1uA shutdown) */
	if (ktz->enn_gpio) {
		gpiod_set_value_cansleep(ktz->enn_gpio, 0);
		usleep_range(2000, 3000);
	}

	if (ktz->enp_gpio) {
		gpiod_set_value_cansleep(ktz->enp_gpio, 0);
		usleep_range(2000, 3000);
	}

	if (ktz->enable_gpio)
		gpiod_set_value_cansleep(ktz->enable_gpio, 0);

	ktz->bias_enabled = false;
	ktz->hw_enabled = false;
	ktz->led_on = false;
	ktz->led_state_valid = false;

	return 0;
}

int ktz8866_set_lcd_bias(bool enable)
{
	struct ktz8866 *ktz;
	int ret = 0;

	mutex_lock(&ktz8866_priv_lock);
	ktz = priv;
	if (!ktz) {
		mutex_unlock(&ktz8866_priv_lock);
		return 0;
	}

	mutex_lock(&ktz->lock);
	if (enable)
		ret = ktz8866_bias_power_on_locked(ktz);
	else
		ret = ktz8866_bias_power_off_locked(ktz);
	mutex_unlock(&ktz->lock);
	mutex_unlock(&ktz8866_priv_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(ktz8866_set_lcd_bias);

static int bl_ic_ktz8866_enable_locked(struct ktz8866 *ktz, bool enable)
{
	int ret;

	if (ktz->led_state_valid && ktz->led_on == enable)
		return 0;

	if (enable) {
		/* LED Backlight Driver registers */
		/* BL_CFG1: OVP=34.0V, linear BLED, PWM Disabled */
		ret = ktz8866_write(ktz, BL_CFG1, 0xda);
		if (ret)
			goto error;
		/* BL_OPTION2: inductance 4.7uH, BL_CURRENT_LIMIT 2.5A */
		ret = ktz8866_write(ktz, BL_OPTION2, 0x37);
		if (ret)
			goto error;
		/* enable backlight and 4 / 6 backlight regions */
		ret = ktz8866_update_bits(ktz, BL_EN,
					  BL_EN_BIT | CURRENT_SINKS_MASK,
					  BL_EN_BIT | GENMASK(3, 0));
	} else {
		ret = ktz8866_write(ktz, BL_EN, 0);
	}

	if (ret)
		goto error;

	ktz->led_on = enable;
	ktz->led_state_valid = true;

	return 0;

error:
	ktz->led_state_valid = false;
	return ret;
}

static int ktz8866_backlight_update_status(struct backlight_device *backlight_dev)
{
	struct ktz8866 *ktz = bl_get_data(backlight_dev);
	unsigned int brightness = backlight_get_brightness(backlight_dev);
	int ret = 0;

	mutex_lock(&ktz->lock);

	if (!ktz->hw_enabled) {
		if (!brightness) {
			ktz->led_on = false;
			ktz->led_state_valid = false;
			goto out_unlock;
		}
		ret = ktz8866_hw_power_on_locked(ktz);
		if (ret)
			goto out_unlock;
	}

	if (!brightness) {
		ret = bl_ic_ktz8866_enable_locked(ktz, false);
		if (ret)
			goto out_unlock;
	}

	ret = ktz8866_write(ktz, BL_BRT_LSB, FIELD_GET(LOWER_BYTE, brightness));
	if (ret)
		goto error;
	ret = ktz8866_write(ktz, BL_BRT_MSB, FIELD_GET(HIGHER_BYTE, brightness));
	if (ret)
		goto error;

	if (brightness) {
		ret = bl_ic_ktz8866_enable_locked(ktz, true);
		if (ret)
			goto error;
	}

	goto out_unlock;

error:
	bl_ic_ktz8866_enable_locked(ktz, false);
out_unlock:
	mutex_unlock(&ktz->lock);
	return ret;
}

static const struct backlight_ops ktz8866_backlight_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = ktz8866_backlight_update_status,
};

static void ktz8866_init(struct ktz8866 *ktz)
{
	mutex_lock(&ktz->lock);
	if (ktz->enable_gpio) {
		gpiod_set_value_cansleep(ktz->enable_gpio, 1);
		mdelay(1);
	}
	ktz->hw_enabled = true;

	ktz8866_write(ktz, LCD_BOOST_CFG, 0x30);
	ktz8866_write(ktz, OUTP_CFG, 0x28);
	ktz8866_write(ktz, OUTN_CFG, 0x28);
	ktz8866_write(ktz, LCD_BIAS_CFG1, LCD_BIAS_EN);
	mdelay(1);

	if (ktz->enp_gpio) {
		gpiod_set_value_cansleep(ktz->enp_gpio, 1);
		mdelay(1);
	}
	if (ktz->enn_gpio)
		gpiod_set_value_cansleep(ktz->enn_gpio, 1);

	ktz->bias_enabled = true;
	ktz8866_save_regs_locked(ktz);
	mutex_unlock(&ktz->lock);
}

static void ktz8866_slave_regmap_exit(void *data)
{
	regmap_exit(data);
}

static int ktz8866_slave_register(struct ktz8866 *ktz)
{
	struct device *dev = &ktz->client->dev;
	struct ktz8866_slave *slave;
	struct i2c_client *client;
	struct device_node *np;
	int ret;

	np = of_parse_phandle(dev->of_node, "secondary", 0);
	if (!np)
		return 0;

	client = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!client)
		return -EPROBE_DEFER;

	slave = devm_kzalloc(dev, sizeof(*slave), GFP_KERNEL);
	if (!slave) {
		put_device(&client->dev);
		return -ENOMEM;
	}

	slave->client = client;
	slave->regmap = regmap_init_i2c(client, &ktz8866_regmap_config);
	if (IS_ERR(slave->regmap)) {
		ret = PTR_ERR(slave->regmap);
		put_device(&client->dev);
		return dev_err_probe(dev, ret, "failed to init slave regmap\n");
	}

	put_device(&client->dev);

	ret = devm_add_action_or_reset(dev, ktz8866_slave_regmap_exit, slave->regmap);
	if (ret)
		return ret;

	ktz->slave = slave;

	return 0;
}

static ssize_t reg_dump_show(struct device *dev,
			     struct device_attribute *attr,
			     char *buf)
{
	struct backlight_device *bd = dev_get_drvdata(dev);
	struct ktz8866 *ktz = bl_get_data(bd);
	unsigned int val;
	ssize_t len = 0;
	int i, ret;

	mutex_lock(&ktz->lock);
	if (!ktz->hw_enabled) {
		len = sysfs_emit(buf, "hw_en=0 (shutdown)\n");
		mutex_unlock(&ktz->lock);
		return len;
	}

	for (i = 0; i <= REG_MAX; ++i) {
		ret = regmap_read(ktz->regmap, i, &val);
		if (ret)
			len += sysfs_emit_at(buf, len, "master[%02x]: err(%d)", i, ret);
		else
			len += sysfs_emit_at(buf, len, "master[%02x]: %02x", i, val);

		if (ktz->slave) {
			ret = regmap_read(ktz->slave->regmap, i, &val);
			if (ret)
				len += sysfs_emit_at(buf, len, ", slave[%02x]: err(%d)", i, ret);
			else
				len += sysfs_emit_at(buf, len, ", slave[%02x]: %02x", i, val);
		}
		len += sysfs_emit_at(buf, len, "\n");
	}
	mutex_unlock(&ktz->lock);

	return len;
}

static ssize_t reg_dump_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t size)
{
	struct backlight_device *bd = dev_get_drvdata(dev);
	struct ktz8866 *ktz = bl_get_data(bd);
	unsigned int val, reg;
	int ret, dual;

	ret = sscanf(buf, "%x %x %d", &reg, &val, &dual);
	if (ret != 3 || reg > REG_MAX || val > 0xff)
		return -EINVAL;

	mutex_lock(&ktz->lock);
	if (!ktz->hw_enabled) {
		mutex_unlock(&ktz->lock);
		return -EIO;
	}

	dev_dbg(dev, "write 0x%02x to 0x%02x, dual=%d\n", val, reg, !!dual);
	if (dual)
		ktz8866_ic_write_byte_dual(ktz, reg, val);
	else
		ktz8866_ic_write_byte_single(ktz, reg, val);
	mutex_unlock(&ktz->lock);

	return size;
}

static DEVICE_ATTR_RW(reg_dump);

static struct attribute *ktz8866_reg_attrs[] = {
	&dev_attr_reg_dump.attr,
	NULL,
};
ATTRIBUTE_GROUPS(ktz8866_reg);

static int ktz8866_probe(struct i2c_client *client)
{
	struct backlight_device *backlight_dev;
	struct backlight_properties props = {};
	struct ktz8866 *ktz;
	int ret = 0;

	ktz = devm_kzalloc(&client->dev, sizeof(*ktz), GFP_KERNEL);
	if (!ktz)
		return -ENOMEM;

	mutex_init(&ktz->lock);
	ktz->client = client;
	ktz->regmap = devm_regmap_init_i2c(client, &ktz8866_regmap_config);
	if (IS_ERR(ktz->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(ktz->regmap), "failed to init regmap\n");

	ktz->enable_gpio = devm_gpiod_get_optional(&client->dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(ktz->enable_gpio))
		return PTR_ERR(ktz->enable_gpio);

	ktz->enp_gpio = devm_gpiod_get_optional(&client->dev, "enp", GPIOD_OUT_HIGH);
	if (IS_ERR(ktz->enp_gpio))
		return PTR_ERR(ktz->enp_gpio);

	ktz->enn_gpio = devm_gpiod_get_optional(&client->dev, "enn", GPIOD_OUT_HIGH);
	if (IS_ERR(ktz->enn_gpio))
		return PTR_ERR(ktz->enn_gpio);

	props.type = BACKLIGHT_RAW;
	props.max_brightness = MAX_BRIGHTNESS;
	props.brightness = DEFAULT_BRIGHTNESS;
	props.scale = BACKLIGHT_SCALE_LINEAR;

	ret = ktz8866_slave_register(ktz);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to register slave\n");

	ktz8866_init(ktz);

	backlight_dev = devm_backlight_device_register(&client->dev, "ktz8866-backlight",
					&client->dev, ktz, &ktz8866_backlight_ops, &props);
	if (IS_ERR(backlight_dev))
		return dev_err_probe(&client->dev, PTR_ERR(backlight_dev),
				"failed to register backlight device\n");

	i2c_set_clientdata(client, backlight_dev);

	mutex_lock(&ktz8866_priv_lock);
	priv = ktz;
	mutex_unlock(&ktz8866_priv_lock);

	dev_info(&client->dev, "initialized\n");

	return 0;
}

static void ktz8866_shutdown(struct i2c_client *client)
{
	struct backlight_device *bd = i2c_get_clientdata(client);
	struct ktz8866 *ktz;

	if (!bd)
		return;

	ktz = bl_get_data(bd);
	mutex_lock(&ktz->lock);
	ktz8866_bias_power_off_locked(ktz);
	mutex_unlock(&ktz->lock);
}

static void ktz8866_remove(struct i2c_client *client)
{
	struct backlight_device *bd = i2c_get_clientdata(client);
	struct ktz8866 *ktz = bl_get_data(bd);

	mutex_lock(&ktz8866_priv_lock);
	if (priv == ktz)
		priv = NULL;
	mutex_unlock(&ktz8866_priv_lock);

	bd->props.brightness = 0;
	backlight_update_status(bd);

	mutex_lock(&ktz->lock);
	ktz8866_bias_power_off_locked(ktz);
	mutex_unlock(&ktz->lock);
}

static const struct i2c_device_id ktz8866_ids[] = {
	{ "ktz8866" },
	{}
};
MODULE_DEVICE_TABLE(i2c, ktz8866_ids);

static const struct of_device_id ktz8866_match_table[] = {
	{
		.compatible = "kinetic,ktz8866",
	},
	{},
};
MODULE_DEVICE_TABLE(of, ktz8866_match_table);

static struct i2c_driver ktz8866_driver = {
	.driver = {
		.name = "ktz8866",
		.of_match_table = ktz8866_match_table,
		.dev_groups = ktz8866_reg_groups,
	},
	.probe = ktz8866_probe,
	.remove = ktz8866_remove,
	.shutdown = ktz8866_shutdown,
	.id_table = ktz8866_ids,
};

module_i2c_driver(ktz8866_driver);

MODULE_DESCRIPTION("Kinetic KTZ8866 Backlight Driver");
MODULE_AUTHOR("Jianhua Lu <lujianhua000@gmail.com>");
MODULE_LICENSE("GPL");
