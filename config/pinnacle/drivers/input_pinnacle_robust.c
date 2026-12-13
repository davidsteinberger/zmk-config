/*
 * Copyright (c) 2024 Ilia Kharin
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Copy of Zephyr's drivers/input/input_pinnacle.c (Zephyr v4.1.0+zmk-fixes,
 * 10ba6d0cb38b) with these changes:
 *
 * - If only the MCU restarted (waking from sleep, flashing) and the pad still
 *   has exactly our settings, it is not reset: it keeps the calibration it
 *   made untouched, instead of recalibrating under the finger that woke it.
 * - Setup runs in a work item instead of blocking boot. If it fails (e.g. the
 *   pad reads back FirmwareId 0 after the MCU restarted while the pad stayed
 *   powered), the pad gets a blind software reset and setup is retried.
 * - calibration-delay-ms after setup, the pad is calibrated again, as soon as
 *   it has been untouched for calibration-idle-ms. Waking the board with a key
 *   press calibrates the pad with a hand right next to it, which leaves it
 *   slow and stuttery until power is cut.
 * - pinnacle_robust_calibrate() lets a key trigger a calibration.
 * - The data-ready interrupt is edge-triggered. If an edge is missed or a read
 *   fails, the pin stays high and no edge ever comes again. The work item now
 *   drains while the pin is high, and a watchdog services a pin that stays
 *   high. Repeated read failures trigger a full setup.
 * - The tap button is only reported when it changes, not with every packet.
 *
 * Everything from the register definitions to pinnacle_scale_sample() is
 * unchanged from upstream.
 */

#define DT_DRV_COMPAT cirque_pinnacle_robust

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#if DT_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
#include <zephyr/drivers/i2c.h>
#endif
#if DT_ANY_INST_ON_BUS_STATUS_OKAY(spi)
#include <zephyr/drivers/spi.h>
#endif
#include <zephyr/init.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zmk/workqueue.h>

#include <pinnacle_robust.h>

LOG_MODULE_REGISTER(pinnacle, CONFIG_INPUT_LOG_LEVEL);

/*
 * Register Access Protocol Standard Registers.
 * Standard registers have 5-bit addresses, BIT[4:0], that range from
 * 0x00 to 0x1F. For reading, a register address has to be combined with
 * 0xA0 for reading and 0x80 for writing bits, BIT[7:5].
 */
#define PINNACLE_REG_FIRMWARE_ID      0x00 /* R */
#define PINNACLE_REG_FIRMWARE_VERSION 0x01 /* R */
#define PINNACLE_REG_STATUS1          0x02 /* R/W */
#define PINNACLE_REG_SYS_CONFIG1      0x03 /* R/W */
#define PINNACLE_REG_FEED_CONFIG1     0x04 /* R/W */
#define PINNACLE_REG_FEED_CONFIG2     0x05 /* R/W */
#define PINNACLE_REG_FEED_CONFIG3     0x06 /* R/W */
#define PINNACLE_REG_CAL_CONFIG1      0x07 /* R/W */
#define PINNACLE_REG_PS2_AUX_CONTROL  0x08 /* R/W */
#define PINNACLE_REG_SAMPLE_RATE      0x09 /* R/W */
#define PINNACLE_REG_Z_IDLE           0x0A /* R/W */
#define PINNACLE_REG_Z_SCALER         0x0B /* R/W */
#define PINNACLE_REG_SLEEP_INTERVAL   0x0C /* R/W */
#define PINNACLE_REG_SLEEP_TIMER      0x0D /* R/W */
#define PINNACLE_REG_EMI_THRESHOLD    0x0E /* R/W */
#define PINNACLE_REG_PACKET_BYTE0     0x12 /* R */
#define PINNACLE_REG_PACKET_BYTE1     0x13 /* R */
#define PINNACLE_REG_PACKET_BYTE2     0x14 /* R */
#define PINNACLE_REG_PACKET_BYTE3     0x15 /* R */
#define PINNACLE_REG_PACKET_BYTE4     0x16 /* R */
#define PINNACLE_REG_PACKET_BYTE5     0x17 /* R */
#define PINNACLE_REG_GPIO_A_CTRL      0x18 /* R/W */
#define PINNACLE_REG_GPIO_A_DATA      0x19 /* R/W */
#define PINNACLE_REG_GPIO_B_CTRL_DATA 0x1A /* R/W */
/* Value of the extended register */
#define PINNACLE_REG_ERA_VALUE        0x1B /* R/W */
/* High byte BIT[15:8] of the 16 bit extended register */
#define PINNACLE_REG_ERA_ADDR_HIGH    0x1C /* R/W */
/* Low byte BIT[7:0] of the 16 bit extended register */
#define PINNACLE_REG_ERA_ADDR_LOW     0x1D /* R/W */
#define PINNACLE_REG_ERA_CTRL         0x1E /* R/W */
#define PINNACLE_REG_PRODUCT_ID       0x1F /* R */

/* Extended Register Access */
#define PINNACLE_ERA_REG_CONFIG 0x0187 /* R/W */

/* Firmware ASIC ID value */
#define PINNACLE_FIRMWARE_ID 0x07

/* Status1 definition */
#define PINNACLE_STATUS1_SW_DR BIT(2)
#define PINNACLE_STATUS1_SW_CC BIT(3)

/* SysConfig1 definition */
#define PINNACLE_SYS_CONFIG1_RESET          BIT(0)
#define PINNACLE_SYS_CONFIG1_SHUTDOWN       BIT(1)
#define PINNACLE_SYS_CONFIG1_LOW_POWER_MODE BIT(2)

/* FeedConfig1 definition */
#define PINNACLE_FEED_CONFIG1_FEED_ENABLE        BIT(0)
#define PINNACLE_FEED_CONFIG1_DATA_MODE_ABSOLUTE BIT(1)
#define PINNACLE_FEED_CONFIG1_FILTER_DISABLE     BIT(2)
#define PINNACLE_FEED_CONFIG1_X_DISABLE          BIT(3)
#define PINNACLE_FEED_CONFIG1_Y_DISABLE          BIT(4)
#define PINNACLE_FEED_CONFIG1_X_INVERT           BIT(6)
#define PINNACLE_FEED_CONFIG1_Y_INVERT           BIT(7)
/* X max to 0 */
#define PINNACLE_FEED_CONFIG1_X_DATA_INVERT      BIT(6)
/* Y max to 0 */
#define PINNACLE_FEED_CONFIG1_Y_DATA_INVERT      BIT(7)

/* FeedConfig2 definition */
#define PINNACLE_FEED_CONFIG2_INTELLIMOUSE_ENABLE   BIT(0)
#define PINNACLE_FEED_CONFIG2_ALL_TAPS_DISABLE      BIT(1)
#define PINNACLE_FEED_CONFIG2_SECONDARY_TAP_DISABLE BIT(2)
#define PINNACLE_FEED_CONFIG2_SCROLL_DISABLE        BIT(3)
#define PINNACLE_FEED_CONFIG2_GLIDE_EXTEND_DISABLE  BIT(4)
/* 90 degrees rotation */
#define PINNACLE_FEED_CONFIG2_SWAP_X_AND_Y          BIT(7)

/* Relative position status in PacketByte0 */
#define PINNACLE_PACKET_BYTE0_BTN_PRIMARY  BIT(0)
#define PINNACLE_PACKET_BYTE0_BTN_SECONDRY BIT(1)

/* Extended Register Access Control */
#define PINNACLE_ERA_CTRL_READ           BIT(0)
#define PINNACLE_ERA_CTRL_WRITE          BIT(1)
#define PINNACLE_ERA_CTRL_READ_AUTO_INC  BIT(2)
#define PINNACLE_ERA_CTRL_WRITE_AUTO_INC BIT(3)
/* Asserting both BIT(1) and BIT(0) means WRITE/Verify */
#define PINNACLE_ERA_CTRL_WRITE_VERIFY   (BIT(1) | BIT(0))
#define PINNACLE_ERA_CTRL_COMPLETE       0x00

/* Extended Register Access Config */
#define PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X1 0x00
#define PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X2 0x40
#define PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X3 0x80
#define PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X4 0xC0

/*
 * Delay and retry count for waiting completion of calibration with 200 ms of
 * timeout.
 */
#define PINNACLE_CALIBRATION_AWAIT_DELAY_POLL_US 50000
#define PINNACLE_CALIBRATION_AWAIT_RETRY_COUNT   4

/*
 * Delay and retry count for waiting completion of ERA command with 50 ms of
 * timeout.
 */
#define PINNACLE_ERA_AWAIT_DELAY_POLL_US 10000
#define PINNACLE_ERA_AWAIT_RETRY_COUNT   5

/* Special definitions */
#define PINNACLE_SPI_FB 0xFB /* Filler byte */
#define PINNACLE_SPI_FC 0xFC /* Auto-increment byte */

/* Read and write masks */
#define PINNACLE_READ_MSK  0xA0
#define PINNACLE_WRITE_MSK 0x80

/* Read and write register addresses */
#define PINNACLE_READ_REG(addr)  (PINNACLE_READ_MSK | addr)
#define PINNACLE_WRITE_REG(addr) (PINNACLE_WRITE_MSK | addr)

struct pinnacle_bus {
	union {
#if DT_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
		struct i2c_dt_spec i2c;
#endif
#if DT_ANY_INST_ON_BUS_STATUS_OKAY(spi)
		struct spi_dt_spec spi;
#endif
	};
	bool (*is_ready)(const struct pinnacle_bus *bus);
	int (*write)(const struct pinnacle_bus *bus, uint8_t address, uint8_t value);
	int (*seq_write)(const struct pinnacle_bus *bus, uint8_t *address, uint8_t *value,
			 uint8_t count);
	int (*read)(const struct pinnacle_bus *bus, uint8_t address, uint8_t *value);
	int (*seq_read)(const struct pinnacle_bus *bus, uint8_t address, uint8_t *data,
			uint8_t count);
};

enum pinnacle_sensitivity {
	PINNACLE_SENSITIVITY_X1,
	PINNACLE_SENSITIVITY_X2,
	PINNACLE_SENSITIVITY_X3,
	PINNACLE_SENSITIVITY_X4,
};

struct pinnacle_config {
	const struct pinnacle_bus bus;
	struct gpio_dt_spec dr_gpio;

	enum pinnacle_sensitivity sensitivity;
	bool relative_mode;
	bool sleep_mode_enable;
	uint8_t idle_packets_count;

	bool clipping_enabled;
	bool scaling_enabled;
	bool invert_x;
	bool invert_y;
	bool primary_tap_enabled;
	bool swap_xy;

	uint16_t active_range_x_min;
	uint16_t active_range_x_max;
	uint16_t active_range_y_min;
	uint16_t active_range_y_max;

	uint16_t resolution_x;
	uint16_t resolution_y;

	uint32_t calibration_delay_ms;
	uint32_t calibration_idle_ms;
	uint8_t init_retries;
	uint32_t watchdog_interval_ms;
};

union pinnacle_sample {
	struct {
		uint16_t abs_x;
		uint16_t abs_y;
		uint8_t abs_z;
	};
	struct {
		int16_t rel_x;
		int16_t rel_y;
		bool btn_primary;
	};
};

struct pinnacle_data {
	union pinnacle_sample sample;
	const struct device *dev;
	struct gpio_callback dr_cb_data;
	/* Reads packets; runs on the system work queue like upstream. */
	struct k_work work;
	/* Setup and calibration block for up to ~250 ms: low-priority queue. */
	struct k_work_delayable setup_work;
	struct k_work_delayable calibrate_work;
	struct k_work_delayable watchdog_work;
	/* Serialises bus access between the work items above. */
	struct k_mutex lock;
	bool ready;
	bool btn_primary;
	bool dr_was_high;
	/* Only the first setup after boot may keep the pad's existing setup. */
	bool warm_start_allowed;
	/* Uptime of the last packet; the pad only sends packets while touched. */
	int64_t last_touch_ms;
	/* last_touch_ms as the watchdog saw it on its previous run. */
	int64_t watchdog_last_touch_ms;
	uint8_t calibration_postponed;
	/* Set by the calibrate key; read and cleared by the calibrate work. */
	atomic_t key_request;
	uint8_t setup_attempts;
	uint8_t read_failures;
};

static inline bool pinnacle_bus_is_ready(const struct device *dev)
{
	const struct pinnacle_config *config = dev->config;

	return config->bus.is_ready(&config->bus);
}

static inline int pinnacle_write(const struct device *dev, uint8_t address, uint8_t value)
{
	const struct pinnacle_config *config = dev->config;

	return config->bus.write(&config->bus, address, value);
}
static inline int pinnacle_seq_write(const struct device *dev, uint8_t *address, uint8_t *value,
				     uint8_t count)
{
	const struct pinnacle_config *config = dev->config;

	return config->bus.seq_write(&config->bus, address, value, count);
}
static inline int pinnacle_read(const struct device *dev, uint8_t address, uint8_t *value)
{
	const struct pinnacle_config *config = dev->config;

	return config->bus.read(&config->bus, address, value);
}

static inline int pinnacle_seq_read(const struct device *dev, uint8_t address, uint8_t *data,
				    uint8_t count)
{
	const struct pinnacle_config *config = dev->config;

	return config->bus.seq_read(&config->bus, address, data, count);
}

static inline int pinnacle_clear_cmd_complete(const struct device *dev)
{
	const struct pinnacle_config *config = dev->config;

	return config->bus.write(&config->bus, PINNACLE_REG_STATUS1, 0x00);
}

static int pinnacle_era_wait_for_completion(const struct device *dev)
{
	bool ret;
	uint8_t value;

	ret = WAIT_FOR(pinnacle_read(dev, PINNACLE_REG_ERA_CTRL, &value) == 0 &&
		       value == PINNACLE_ERA_CTRL_COMPLETE,
		       PINNACLE_ERA_AWAIT_RETRY_COUNT * PINNACLE_ERA_AWAIT_DELAY_POLL_US,
		       k_sleep(K_USEC(PINNACLE_ERA_AWAIT_DELAY_POLL_US)));
	if (!ret) {
		return -EIO;
	}

	return 0;
}

static int pinnacle_era_write(const struct device *dev, uint16_t address, uint8_t value)
{
	uint8_t address_buf[] = {
		PINNACLE_REG_ERA_VALUE,
		PINNACLE_REG_ERA_ADDR_HIGH,
		PINNACLE_REG_ERA_ADDR_LOW,
		PINNACLE_REG_ERA_CTRL,
	};
	uint8_t value_buf[] = {
		value,
		address >> 8,
		address & 0xFF,
		PINNACLE_ERA_CTRL_WRITE,
	};
	int rc;

	rc = pinnacle_seq_write(dev, address_buf, value_buf, sizeof(address_buf));
	if (rc) {
		return rc;
	}

	return pinnacle_era_wait_for_completion(dev);
}

static int pinnacle_era_read(const struct device *dev, uint16_t address, uint8_t *value)
{
	uint8_t address_buf[] = {
		PINNACLE_REG_ERA_ADDR_HIGH,
		PINNACLE_REG_ERA_ADDR_LOW,
		PINNACLE_REG_ERA_CTRL,
	};
	uint8_t value_buf[] = {
		address >> 8,
		address & 0xFF,
		PINNACLE_ERA_CTRL_READ,
	};
	int rc;

	rc = pinnacle_seq_write(dev, address_buf, value_buf, sizeof(address_buf));
	if (rc) {
		return rc;
	}

	rc = pinnacle_era_wait_for_completion(dev);
	if (rc) {
		return rc;
	}

	return pinnacle_read(dev, PINNACLE_REG_ERA_VALUE, value);
}

static int pinnacle_set_sensitivity(const struct device *dev)
{
	const struct pinnacle_config *config = dev->config;

	uint8_t value;
	int rc;

	rc = pinnacle_era_read(dev, PINNACLE_ERA_REG_CONFIG, &value);
	if (rc) {
		return rc;
	}

	/* Clear BIT(7) and BIT(6) */
	value &= 0x3F;

	switch (config->sensitivity) {
	case PINNACLE_SENSITIVITY_X1:
		value |= PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X1;
		break;
	case PINNACLE_SENSITIVITY_X2:
		value |= PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X2;
		break;
	case PINNACLE_SENSITIVITY_X3:
		value |= PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X3;
		break;
	case PINNACLE_SENSITIVITY_X4:
		value |= PINNACLE_ERA_CONFIG_ADC_ATTENUATION_X4;
		break;
	}

	rc = pinnacle_era_write(dev, PINNACLE_ERA_REG_CONFIG, value);
	if (rc) {
		return rc;
	}

	/* Clear SW_CC after setting sensitivity */
	rc = pinnacle_clear_cmd_complete(dev);
	if (rc) {
		return rc;
	}

	return 0;
}

#if DT_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
static bool pinnacle_is_ready_i2c(const struct pinnacle_bus *bus)
{
	if (!i2c_is_ready_dt(&bus->i2c)) {
		LOG_ERR("I2C bus %s is not ready", bus->i2c.bus->name);
		return false;
	}

	return true;
}

static int pinnacle_write_i2c(const struct pinnacle_bus *bus, uint8_t address, uint8_t value)
{
	uint8_t buf[] = {PINNACLE_WRITE_REG(address), value};

	return i2c_write_dt(&bus->i2c, buf, 2);
}

static int pinnacle_seq_write_i2c(const struct pinnacle_bus *bus, uint8_t *address, uint8_t *value,
				  uint8_t count)
{
	uint8_t buf[count * 2];

	for (uint8_t i = 0; i < count; ++i) {
		buf[i * 2] = PINNACLE_WRITE_REG(address[i]);
		buf[i * 2 + 1] = value[i];
	}

	return i2c_write_dt(&bus->i2c, buf, count * 2);
}

static int pinnacle_read_i2c(const struct pinnacle_bus *bus, uint8_t address, uint8_t *value)
{
	uint8_t reg = PINNACLE_READ_REG(address);

	return i2c_write_read_dt(&bus->i2c, &reg, 1, value, 1);
}

static int pinnacle_seq_read_i2c(const struct pinnacle_bus *bus, uint8_t address, uint8_t *buf,
				 uint8_t count)
{
	uint8_t reg = PINNACLE_READ_REG(address);

	return i2c_burst_read_dt(&bus->i2c, reg, buf, count);
}
#endif /* DT_ANY_INST_ON_BUS_STATUS_OKAY(i2c) */

#if DT_ANY_INST_ON_BUS_STATUS_OKAY(spi)
static bool pinnacle_is_ready_spi(const struct pinnacle_bus *bus)
{
	if (!spi_is_ready_dt(&bus->spi)) {
		LOG_ERR("SPI bus %s is not ready", bus->spi.bus->name);
		return false;
	}

	return true;
}

static int pinnacle_write_spi(const struct pinnacle_bus *bus, uint8_t address, uint8_t value)
{
	uint8_t tx_data[] = {
		PINNACLE_WRITE_REG(address),
		value,
	};
	const struct spi_buf tx_buf[] = {{
		.buf = tx_data,
		.len = sizeof(tx_data),
	}};
	const struct spi_buf_set tx_set = {
		.buffers = tx_buf,
		.count = ARRAY_SIZE(tx_buf),
	};

	return spi_write_dt(&bus->spi, &tx_set);
}

static int pinnacle_seq_write_spi(const struct pinnacle_bus *bus, uint8_t *address, uint8_t *value,
				  uint8_t count)
{
	uint8_t tx_data[count * 2];
	const struct spi_buf tx_buf[] = {{
		.buf = tx_data,
		.len = sizeof(tx_data),
	}};
	const struct spi_buf_set tx_set = {
		.buffers = tx_buf,
		.count = ARRAY_SIZE(tx_buf),
	};

	for (uint8_t i = 0; i < count; ++i) {
		tx_data[i * 2] = PINNACLE_WRITE_REG(address[i]);
		tx_data[i * 2 + 1] = value[i];
	}

	return spi_write_dt(&bus->spi, &tx_set);
}

static int pinnacle_read_spi(const struct pinnacle_bus *bus, uint8_t address, uint8_t *value)
{
	uint8_t tx_data[] = {
		PINNACLE_READ_REG(address),
		PINNACLE_SPI_FB,
		PINNACLE_SPI_FB,
		PINNACLE_SPI_FB,
	};
	const struct spi_buf tx_buf[] = {{
		.buf = tx_data,
		.len = sizeof(tx_data),
	}};
	const struct spi_buf_set tx_set = {
		.buffers = tx_buf,
		.count = ARRAY_SIZE(tx_buf),
	};

	const struct spi_buf rx_buf[] = {
		{
			.buf = NULL,
			.len = 3,
		},
		{
			.buf = value,
			.len = 1,
		},
	};
	const struct spi_buf_set rx_set = {
		.buffers = rx_buf,
		.count = ARRAY_SIZE(rx_buf),
	};

	int rc;

	rc = spi_transceive_dt(&bus->spi, &tx_set, &rx_set);
	if (rc) {
		LOG_ERR("Failed to read from SPI %s", bus->spi.bus->name);
		return rc;
	}

	return 0;
}

static int pinnacle_seq_read_spi(const struct pinnacle_bus *bus, uint8_t address, uint8_t *buf,
				 uint8_t count)
{

	uint8_t size = count + 3;
	uint8_t tx_data[size];

	tx_data[0] = PINNACLE_READ_REG(address);
	tx_data[1] = PINNACLE_SPI_FC;
	tx_data[2] = PINNACLE_SPI_FC;

	uint8_t i = 3;

	for (; i < (count + 2); ++i) {
		tx_data[i] = PINNACLE_SPI_FC;
	}

	tx_data[i++] = PINNACLE_SPI_FB;

	const struct spi_buf tx_buf[] = {{
		.buf = tx_data,
		.len = size,
	}};
	const struct spi_buf_set tx_set = {
		.buffers = tx_buf,
		.count = 1,
	};

	const struct spi_buf rx_buf[] = {
		{
			.buf = NULL,
			.len = 3,
		},
		{
			.buf = buf,
			.len = count,
		},
	};
	const struct spi_buf_set rx_set = {
		.buffers = rx_buf,
		.count = ARRAY_SIZE(rx_buf),
	};

	int rc;

	rc = spi_transceive_dt(&bus->spi, &tx_set, &rx_set);
	if (rc) {
		LOG_ERR("Failed to read from SPI %s", bus->spi.bus->name);
		return rc;
	}

	return 0;
}
#endif /* DT_ANY_INST_ON_BUS_STATUS_OKAY(spi) */

static void pinnacle_decode_sample(const struct device *dev, uint8_t *rx,
				   union pinnacle_sample *sample)
{
	const struct pinnacle_config *config = dev->config;

	if (config->relative_mode) {
		if (config->primary_tap_enabled) {
			sample->btn_primary = (rx[0] & BIT(0)) == BIT(0);
		}
		sample->rel_x = ((rx[0] & BIT(4)) == BIT(4)) ? -(256 - rx[1]) : rx[1];
		sample->rel_y = ((rx[0] & BIT(5)) == BIT(5)) ? -(256 - rx[2]) : rx[2];
	} else {
		sample->abs_x = ((rx[2] & 0x0F) << 8) | rx[0];
		sample->abs_y = ((rx[2] & 0xF0) << 4) | rx[1];
		sample->abs_z = rx[3] & 0x3F;
	}
}

static bool pinnacle_is_idle_sample(const union pinnacle_sample *sample)
{
	return (sample->abs_x == 0 && sample->abs_y == 0 && sample->abs_z == 0);
}

static void pinnacle_clip_sample(const struct device *dev, union pinnacle_sample *sample)
{
	const struct pinnacle_config *config = dev->config;

	if (sample->abs_x < config->active_range_x_min) {
		sample->abs_x = config->active_range_x_min;
	}
	if (sample->abs_x > config->active_range_x_max) {
		sample->abs_x = config->active_range_x_max;
	}
	if (sample->abs_y < config->active_range_y_min) {
		sample->abs_y = config->active_range_y_min;
	}
	if (sample->abs_y > config->active_range_y_max) {
		sample->abs_y = config->active_range_y_max;
	}
}

static void pinnacle_scale_sample(const struct device *dev, union pinnacle_sample *sample)
{
	const struct pinnacle_config *config = dev->config;

	uint16_t range_x = config->active_range_x_max - config->active_range_x_min;
	uint16_t range_y = config->active_range_y_max - config->active_range_y_min;

	sample->abs_x = (uint16_t)((uint32_t)(sample->abs_x - config->active_range_x_min) *
				   config->resolution_x / range_x);
	sample->abs_y = (uint16_t)((uint32_t)(sample->abs_y - config->active_range_y_min) *
				   config->resolution_y / range_y);
}


/* ---- Everything below differs from upstream ---- */

/* CalConfig1: setting this bit forces a calibration; the pad clears it when done. */
#define PINNACLE_CAL_CONFIG1_CALIBRATE BIT(0)
#define PINNACLE_FORCED_CALIBRATION_POLL_MS    10
#define PINNACLE_FORCED_CALIBRATION_TIMEOUT_US 300000

/* Packets read per work run while the data-ready pin stays high. */
#define PINNACLE_MAX_PACKETS_PER_RUN 8
/* Failed reads in a row before the pad is set up again from scratch. */
#define PINNACLE_MAX_READ_FAILURES   5

static inline struct k_work_q *pinnacle_slow_queue(void)
{
	return zmk_workqueue_lowprio_work_q();
}

static inline int pinnacle_set_interrupt(const struct device *dev, bool enable)
{
	const struct pinnacle_config *config = dev->config;

	return gpio_pin_interrupt_configure_dt(&config->dr_gpio,
					       enable ? GPIO_INT_EDGE_TO_ACTIVE : GPIO_INT_DISABLE);
}

static inline bool pinnacle_dr_is_high(const struct device *dev)
{
	const struct pinnacle_config *config = dev->config;

	return gpio_pin_get_dt(&config->dr_gpio) > 0;
}

/* The pin only interrupts on a rising edge: service a pin that is already high. */
static inline void pinnacle_kick_if_pending(const struct device *dev)
{
	struct pinnacle_data *drv_data = dev->data;

	if (pinnacle_dr_is_high(dev)) {
		k_work_submit(&drv_data->work);
	}
}

/*
 * The packet work skips its run when it finds the lock taken. Whoever held the
 * lock unlocks through this, so a pin that went high meanwhile is still read.
 */
static void pinnacle_unlock(const struct device *dev)
{
	struct pinnacle_data *drv_data = dev->data;
	bool ready = drv_data->ready;

	k_mutex_unlock(&drv_data->lock);

	if (ready) {
		pinnacle_kick_if_pending(dev);
	}
}

static void pinnacle_schedule_setup(const struct device *dev, k_timeout_t delay)
{
	struct pinnacle_data *drv_data = dev->data;

	k_work_reschedule_for_queue(pinnacle_slow_queue(), &drv_data->setup_work, delay);
}

static int pinnacle_sample_fetch(const struct device *dev, union pinnacle_sample *sample)
{
	const struct pinnacle_config *config = dev->config;

	uint8_t rx[4];
	int rc;

	if (config->relative_mode) {
		rc = pinnacle_seq_read(dev, PINNACLE_REG_PACKET_BYTE0, rx, 3);
	} else {
		rc = pinnacle_seq_read(dev, PINNACLE_REG_PACKET_BYTE2, rx, 4);
	}

	if (rc) {
		LOG_ERR("Failed to read data from SPI device");
		return rc;
	}

	pinnacle_decode_sample(dev, rx, sample);

	rc = pinnacle_write(dev, PINNACLE_REG_STATUS1, 0x00);
	if (rc) {
		LOG_ERR("Failed to clear SW_CC and SW_DR");
		return rc;
	}

	return 0;
}

static int pinnacle_handle_interrupt(const struct device *dev)
{
	const struct pinnacle_config *config = dev->config;
	struct pinnacle_data *drv_data = dev->data;
	union pinnacle_sample *sample = &drv_data->sample;

	int rc;

	rc = pinnacle_sample_fetch(dev, sample);
	if (rc) {
		LOG_ERR("Failed to read data packets");
		return rc;
	}

	if (config->relative_mode) {
		/*
		 * Upstream reports the tap button with every packet, so every packet
		 * without a tap is another "release" (ZMK logs "Tried to release
		 * button 0 too often"). Report it only when it changes.
		 */
		bool btn_changed = config->primary_tap_enabled &&
				   sample->btn_primary != drv_data->btn_primary;

		if (sample->rel_x == 0 && sample->rel_y == 0 && !btn_changed) {
			return 0;
		}

		input_report_rel(dev, INPUT_REL_X, sample->rel_x, false, K_FOREVER);
		input_report_rel(dev, INPUT_REL_Y, sample->rel_y, !btn_changed, K_FOREVER);
		if (btn_changed) {
			drv_data->btn_primary = sample->btn_primary;
			input_report_key(dev, INPUT_BTN_TOUCH, sample->btn_primary, true,
					 K_FOREVER);
		}
	} else {
		if (config->clipping_enabled && !pinnacle_is_idle_sample(sample)) {
			pinnacle_clip_sample(dev, sample);
			if (config->scaling_enabled) {
				pinnacle_scale_sample(dev, sample);
			}
		}

		input_report_abs(dev, INPUT_ABS_X, sample->abs_x, false, K_FOREVER);
		input_report_abs(dev, INPUT_ABS_Y, sample->abs_y, false, K_FOREVER);
		input_report_abs(dev, INPUT_ABS_Z, sample->abs_z, true, K_FOREVER);
	}

	return 0;
}

static void pinnacle_data_ready_gpio_callback(const struct device *dev, struct gpio_callback *cb,
					      uint32_t pins)
{
	struct pinnacle_data *drv_data = CONTAINER_OF(cb, struct pinnacle_data, dr_cb_data);

	k_work_submit(&drv_data->work);
}

static void pinnacle_work_cb(struct k_work *work)
{
	struct pinnacle_data *drv_data = CONTAINER_OF(work, struct pinnacle_data, work);
	const struct device *dev = drv_data->dev;

	/*
	 * Setup or calibration holds the lock for up to a few hundred ms; don't
	 * block the system work queue on it. They unlock via pinnacle_unlock(),
	 * which reads a pin that went high meanwhile.
	 */
	if (k_mutex_lock(&drv_data->lock, K_NO_WAIT) != 0) {
		return;
	}

	if (!drv_data->ready) {
		k_mutex_unlock(&drv_data->lock);
		return;
	}

	bool more_pending = true;

	for (int i = 0; i < PINNACLE_MAX_PACKETS_PER_RUN; i++) {
		uint8_t status;
		int rc;

		/*
		 * Only read a packet the pad says is new (SW_DR). The pin can lag
		 * behind the Status1 clear, and the watchdog or a kick can run on a
		 * pin that is high for another reason; reading the packet registers
		 * then would report the previous movement a second time.
		 */
		rc = pinnacle_read(dev, PINNACLE_REG_STATUS1, &status);
		if (rc == 0 && (status & PINNACLE_STATUS1_SW_DR) == 0) {
			if (status & PINNACLE_STATUS1_SW_CC) {
				/* A stray SW_CC also holds the pin high. */
				(void)pinnacle_clear_cmd_complete(dev);
			}
			more_pending = false;
			break;
		}

		if (rc == 0) {
			rc = pinnacle_handle_interrupt(dev);
		}

		if (rc != 0) {
			if (++drv_data->read_failures >= PINNACLE_MAX_READ_FAILURES) {
				LOG_ERR("%u failed reads in a row, setting the trackpad up again",
					drv_data->read_failures);
				drv_data->ready = false;
				drv_data->setup_attempts = 0;
				(void)pinnacle_set_interrupt(dev, false);
				pinnacle_schedule_setup(dev, K_NO_WAIT);
			} else {
				/* Try to drop the pin anyway so a new edge can come. */
				(void)pinnacle_clear_cmd_complete(dev);
			}
			/* The watchdog retries; don't spin on a pad that fails reads. */
			more_pending = false;
			break;
		}

		drv_data->read_failures = 0;
		drv_data->last_touch_ms = k_uptime_get();
		/* Upstream reads one packet per edge; keep going while more are ready. */
	}

	k_mutex_unlock(&drv_data->lock);

	/*
	 * Only after a full run: more packets may be waiting, and their edge came
	 * before the clear. Not after an empty one, or a pin stuck high with no
	 * data would resubmit this forever.
	 */
	if (more_pending) {
		k_work_submit(&drv_data->work);
	}
}

static uint8_t pinnacle_sys_config1_value(const struct pinnacle_config *config)
{
	uint8_t value = 0x00;

	if (config->sleep_mode_enable) {
		value |= PINNACLE_SYS_CONFIG1_LOW_POWER_MODE;
	}

	return value;
}

static uint8_t pinnacle_feed_config2_value(const struct pinnacle_config *config)
{
	uint8_t value;

	/* Relative mode features */
	if (config->relative_mode) {
		value = (PINNACLE_FEED_CONFIG2_GLIDE_EXTEND_DISABLE |
			 PINNACLE_FEED_CONFIG2_SCROLL_DISABLE |
			 PINNACLE_FEED_CONFIG2_SECONDARY_TAP_DISABLE);
		if (config->swap_xy) {
			value |= PINNACLE_FEED_CONFIG2_SWAP_X_AND_Y;
		}
		if (!config->primary_tap_enabled) {
			value |= PINNACLE_FEED_CONFIG2_ALL_TAPS_DISABLE;
		}
	} else {
		value = (PINNACLE_FEED_CONFIG2_GLIDE_EXTEND_DISABLE |
			 PINNACLE_FEED_CONFIG2_SCROLL_DISABLE |
			 PINNACLE_FEED_CONFIG2_SECONDARY_TAP_DISABLE |
			 PINNACLE_FEED_CONFIG2_ALL_TAPS_DISABLE);
	}

	return value;
}

static uint8_t pinnacle_feed_config1_value(const struct pinnacle_config *config)
{
	/* Data output flags */
	uint8_t value = PINNACLE_FEED_CONFIG1_FEED_ENABLE;

	if (!config->relative_mode) {
		value |= PINNACLE_FEED_CONFIG1_DATA_MODE_ABSOLUTE;
	}

	/* Datasheet states these are absolute only, but the also work in rel mode */
	if (config->invert_x) {
		value |= PINNACLE_FEED_CONFIG1_X_INVERT;
	}
	if (config->invert_y) {
		value |= PINNACLE_FEED_CONFIG1_Y_INVERT;
	}

	return value;
}

/*
 * True if the pad still runs with exactly the settings pinnacle_configure()
 * writes: only the MCU restarted (waking from sleep, flashing) while the pad
 * kept its power, its settings and its calibration. Resetting it then would
 * calibrate it again, often with a finger on it. A pad that lost power starts
 * with its feed disabled, so it never matches.
 */
static bool pinnacle_kept_setup(const struct device *dev)
{
	const struct pinnacle_config *config = dev->config;
	const struct {
		uint8_t reg;
		uint8_t expected;
	} checks[] = {
		{PINNACLE_REG_FIRMWARE_ID, PINNACLE_FIRMWARE_ID},
		{PINNACLE_REG_SYS_CONFIG1, pinnacle_sys_config1_value(config)},
		{PINNACLE_REG_FEED_CONFIG1, pinnacle_feed_config1_value(config)},
		{PINNACLE_REG_FEED_CONFIG2, pinnacle_feed_config2_value(config)},
		{PINNACLE_REG_Z_IDLE, config->idle_packets_count},
	};
	uint8_t value;

	for (size_t i = 0; i < ARRAY_SIZE(checks); i++) {
		if (pinnacle_read(dev, checks[i].reg, &value) != 0 || value != checks[i].expected) {
			return false;
		}
	}

	return true;
}

/* Register setup from upstream's pinnacle_init(), minus the bus and interrupt setup. */
static int pinnacle_configure(const struct device *dev)
{
	const struct pinnacle_config *config = dev->config;

	int rc;
	bool ret;
	uint8_t value;

	rc = pinnacle_read(dev, PINNACLE_REG_FIRMWARE_ID, &value);
	if (rc) {
		LOG_ERR("Failed to read FirmwareId");
		return rc;
	}

	if (value != PINNACLE_FIRMWARE_ID) {
		LOG_ERR("Incorrect Firmware ASIC ID %x", value);
		return -ENODEV;
	}

	/* Clear CC */
	rc = pinnacle_write(dev, PINNACLE_REG_STATUS1, 0);
	if (rc < 0) {
		LOG_ERR("Failed to clear CC from STATUS1 register (%d)", rc);
		return rc;
	}

	k_usleep(50);
	rc = pinnacle_write(dev, PINNACLE_REG_SYS_CONFIG1, PINNACLE_SYS_CONFIG1_RESET);

	if (rc < 0) {
		LOG_ERR("Failed to write reset to SYS_CONFIG1 (%d)", rc);
		return rc;
	}

	/* Wait until the calibration is completed (SW_CC is asserted) */
	ret = WAIT_FOR(pinnacle_read(dev, PINNACLE_REG_STATUS1, &value) == 0 &&
		       (value & PINNACLE_STATUS1_SW_CC) == PINNACLE_STATUS1_SW_CC,
		       PINNACLE_CALIBRATION_AWAIT_RETRY_COUNT *
		       PINNACLE_CALIBRATION_AWAIT_DELAY_POLL_US,
		       k_sleep(K_USEC(PINNACLE_CALIBRATION_AWAIT_DELAY_POLL_US)));
	if (!ret) {
		LOG_ERR("Failed to wait for calibration completion");
		return -EIO;
	}

	/* Clear SW_CC after Power on Reset */
	rc = pinnacle_clear_cmd_complete(dev);
	if (rc) {
		LOG_ERR("Failed to clear SW_CC in Status1");
		return -EIO;
	}

	/* Set trackpad sensitivity */
	rc = pinnacle_set_sensitivity(dev);
	if (rc) {
		LOG_ERR("Failed to set sensitivity");
		return -EIO;
	}

	rc = pinnacle_write(dev, PINNACLE_REG_SYS_CONFIG1, pinnacle_sys_config1_value(config));
	if (rc) {
		LOG_ERR("Failed to write SysConfig1");
		return rc;
	}

	rc = pinnacle_write(dev, PINNACLE_REG_FEED_CONFIG2, pinnacle_feed_config2_value(config));
	if (rc) {
		LOG_ERR("Failed to write FeedConfig2");
		return rc;
	}

	rc = pinnacle_write(dev, PINNACLE_REG_FEED_CONFIG1, pinnacle_feed_config1_value(config));
	if (rc) {
		LOG_ERR("Failed to enable Feed in FeedConfig1");
		return rc;
	}

	/* Configure count of Z-Idle packets */
	rc = pinnacle_write(dev, PINNACLE_REG_Z_IDLE, config->idle_packets_count);
	if (rc) {
		LOG_ERR("Failed to set count of Z-idle packets");
		return rc;
	}

	return 0;
}

static void pinnacle_setup_work_cb(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pinnacle_data *drv_data = CONTAINER_OF(dwork, struct pinnacle_data, setup_work);
	const struct device *dev = drv_data->dev;
	const struct pinnacle_config *config = dev->config;
	int rc;

	k_mutex_lock(&drv_data->lock, K_FOREVER);

	drv_data->ready = false;
	(void)pinnacle_set_interrupt(dev, false);

	/* Don't leave a tap held down across a re-setup. */
	if (drv_data->btn_primary) {
		drv_data->btn_primary = false;
		input_report_key(dev, INPUT_BTN_TOUCH, 0, true, K_FOREVER);
	}

	bool warm = drv_data->warm_start_allowed;

	drv_data->warm_start_allowed = false;
	drv_data->setup_attempts++;

	if (warm && pinnacle_kept_setup(dev)) {
		/* Drop a packet or command-complete left over from before the restart. */
		rc = pinnacle_clear_cmd_complete(dev);
		if (rc == 0) {
			LOG_INF("Trackpad kept its setup and calibration through the restart");
		}
	} else {
		rc = pinnacle_configure(dev);
	}

	if (rc) {
		LOG_WRN("Trackpad setup failed (%d), attempt %u of %u", rc,
			drv_data->setup_attempts, config->init_retries);
		/* A pad stuck after an MCU restart may still take a reset. */
		(void)pinnacle_write(dev, PINNACLE_REG_SYS_CONFIG1, PINNACLE_SYS_CONFIG1_RESET);

		uint8_t attempts = drv_data->setup_attempts;

		k_mutex_unlock(&drv_data->lock);

		if (attempts < config->init_retries) {
			pinnacle_schedule_setup(dev, K_MSEC(MIN(100 * attempts, 1000)));
		} else {
			LOG_ERR("Giving up on the trackpad; press the calibrate key or "
				"power-cycle to try again");
		}
		return;
	}

	LOG_INF("Trackpad ready after %u attempt(s)", drv_data->setup_attempts);
	drv_data->setup_attempts = 0;
	drv_data->read_failures = 0;
	drv_data->dr_was_high = false;
	drv_data->ready = true;
	(void)pinnacle_set_interrupt(dev, true);

	pinnacle_unlock(dev);

	if (config->calibration_delay_ms > 0) {
		k_work_reschedule_for_queue(pinnacle_slow_queue(), &drv_data->calibrate_work,
					    K_MSEC(config->calibration_delay_ms));
	}
}

static int pinnacle_force_calibration(const struct device *dev)
{
	uint8_t value;
	bool ret;
	int rc;

	rc = pinnacle_read(dev, PINNACLE_REG_CAL_CONFIG1, &value);
	if (rc) {
		return rc;
	}

	rc = pinnacle_write(dev, PINNACLE_REG_CAL_CONFIG1, value | PINNACLE_CAL_CONFIG1_CALIBRATE);
	if (rc) {
		return rc;
	}

	ret = WAIT_FOR(pinnacle_read(dev, PINNACLE_REG_CAL_CONFIG1, &value) == 0 &&
		       (value & PINNACLE_CAL_CONFIG1_CALIBRATE) == 0,
		       PINNACLE_FORCED_CALIBRATION_TIMEOUT_US,
		       k_msleep(PINNACLE_FORCED_CALIBRATION_POLL_MS));
	if (!ret) {
		return -ETIMEDOUT;
	}

	/* Calibration sets SW_CC, which holds the data-ready pin high. */
	return pinnacle_clear_cmd_complete(dev);
}

static void pinnacle_calibrate_work_cb(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pinnacle_data *drv_data = CONTAINER_OF(dwork, struct pinnacle_data, calibrate_work);
	const struct device *dev = drv_data->dev;
	const struct pinnacle_config *config = dev->config;
	int64_t untouched_ms;
	uint8_t postponed;
	int rc;

	bool from_key;

	k_mutex_lock(&drv_data->lock, K_FOREVER);

	from_key = atomic_clear(&drv_data->key_request);

	if (!drv_data->ready) {
		/*
		 * Setup is pending, or it gave up. A pending setup calibrates and
		 * schedules this again. One that gave up gets a fresh round of
		 * attempts, but only from the key, and never on top of a pending one.
		 */
		bool retry = from_key && !k_work_delayable_is_pending(&drv_data->setup_work);

		if (retry) {
			drv_data->setup_attempts = 0;
		}
		k_mutex_unlock(&drv_data->lock);
		if (retry) {
			LOG_INF("Calibrate key: retrying trackpad setup");
			pinnacle_schedule_setup(dev, K_NO_WAIT);
		}
		return;
	}

	/* Calibrating under a finger stores a wrong baseline: wait until it's lifted. */
	untouched_ms = k_uptime_get() - drv_data->last_touch_ms;
	if (untouched_ms < config->calibration_idle_ms) {
		if (drv_data->calibration_postponed < UINT8_MAX) {
			drv_data->calibration_postponed++;
		}
		pinnacle_unlock(dev);
		k_work_reschedule_for_queue(
			pinnacle_slow_queue(), &drv_data->calibrate_work,
			K_MSEC(config->calibration_idle_ms - (uint32_t)untouched_ms));
		return;
	}

	postponed = drv_data->calibration_postponed;
	drv_data->calibration_postponed = 0;

	(void)pinnacle_set_interrupt(dev, false);
	rc = pinnacle_force_calibration(dev);

	if (rc) {
		drv_data->ready = false;
		drv_data->setup_attempts = 0;
		k_mutex_unlock(&drv_data->lock);
		LOG_WRN("Trackpad calibration failed (%d), setting it up again", rc);
		pinnacle_schedule_setup(dev, K_NO_WAIT);
		return;
	}

	(void)pinnacle_set_interrupt(dev, true);
	pinnacle_unlock(dev);

	LOG_INF("Trackpad calibrated (postponed %u time(s) while touched)", postponed);
}

static void pinnacle_watchdog_work_cb(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pinnacle_data *drv_data = CONTAINER_OF(dwork, struct pinnacle_data, watchdog_work);
	const struct device *dev = drv_data->dev;
	const struct pinnacle_config *config = dev->config;

	/* Setup or calibration running: check again next time. */
	if (k_mutex_lock(&drv_data->lock, K_NO_WAIT) == 0) {
		/*
		 * During normal use the pin is high now and then. It counts as stuck
		 * only if it was high at both checks and no packet was read between.
		 */
		bool no_packet_since = drv_data->last_touch_ms == drv_data->watchdog_last_touch_ms;
		bool stuck = drv_data->ready && pinnacle_dr_is_high(dev);

		if (stuck && drv_data->dr_was_high && no_packet_since) {
			LOG_WRN("Data-ready pin stuck high, reading the pending packet");
			k_work_submit(&drv_data->work);
		}
		drv_data->dr_was_high = stuck;
		drv_data->watchdog_last_touch_ms = drv_data->last_touch_ms;
		k_mutex_unlock(&drv_data->lock);
	}

	k_work_schedule(&drv_data->watchdog_work, K_MSEC(config->watchdog_interval_ms));
}

int pinnacle_robust_calibrate(const struct device *dev, k_timeout_t delay)
{
	struct pinnacle_data *drv_data = dev->data;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	/* Runs in the key's context: leave all state to the calibrate work. */
	atomic_set(&drv_data->key_request, 1);
	k_work_reschedule_for_queue(pinnacle_slow_queue(), &drv_data->calibrate_work, delay);
	return 0;
}

static int pinnacle_init(const struct device *dev)
{
	struct pinnacle_data *drv_data = dev->data;
	const struct pinnacle_config *config = dev->config;
	const struct gpio_dt_spec *gpio = &config->dr_gpio;
	int rc;

	drv_data->dev = dev;
	k_mutex_init(&drv_data->lock);
	k_work_init(&drv_data->work, pinnacle_work_cb);
	k_work_init_delayable(&drv_data->setup_work, pinnacle_setup_work_cb);
	k_work_init_delayable(&drv_data->calibrate_work, pinnacle_calibrate_work_cb);
	k_work_init_delayable(&drv_data->watchdog_work, pinnacle_watchdog_work_cb);
	drv_data->warm_start_allowed = true;

	if (!pinnacle_bus_is_ready(dev)) {
		return -ENODEV;
	}

	if (gpio->port == NULL) {
		LOG_ERR("data-ready-gpios is required");
		return -EINVAL;
	}

	if (!gpio_is_ready_dt(gpio)) {
		LOG_ERR("GPIO device %s/%d is not ready", gpio->port->name, gpio->pin);
		return -ENODEV;
	}

	rc = gpio_pin_configure_dt(gpio, GPIO_INPUT);
	if (rc) {
		LOG_ERR("Failed to configure %s/%d as input", gpio->port->name, gpio->pin);
		return rc;
	}

	gpio_init_callback(&drv_data->dr_cb_data, pinnacle_data_ready_gpio_callback,
			   BIT(gpio->pin));

	rc = gpio_add_callback(gpio->port, &drv_data->dr_cb_data);
	if (rc) {
		LOG_ERR("Failed to add callback for %s/%d", gpio->port->name, gpio->pin);
		return rc;
	}

	/*
	 * The interrupt stays off until setup succeeds. Setup runs once the
	 * scheduler starts, so a slow or retried setup doesn't hold up boot.
	 */
	pinnacle_schedule_setup(dev, K_NO_WAIT);

	if (config->watchdog_interval_ms > 0) {
		k_work_schedule(&drv_data->watchdog_work, K_MSEC(config->watchdog_interval_ms));
	}

	return 0;
}

#define PINNACLE_CONFIG_BUS_I2C(inst)                                                              \
	.bus = {                                                                                   \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.is_ready = pinnacle_is_ready_i2c,                                                 \
		.write = pinnacle_write_i2c,                                                       \
		.seq_write = pinnacle_seq_write_i2c,                                               \
		.read = pinnacle_read_i2c,                                                         \
		.seq_read = pinnacle_seq_read_i2c,                                                 \
	}

#define PINNACLE_SPI_OP (SPI_OP_MODE_MASTER | SPI_TRANSFER_MSB | SPI_MODE_CPHA | SPI_WORD_SET(8))
#define PINNACLE_CONFIG_BUS_SPI(inst)                                                              \
	.bus = {                                                                                   \
		.spi = SPI_DT_SPEC_INST_GET(inst, PINNACLE_SPI_OP, 0U),                            \
		.is_ready = pinnacle_is_ready_spi,                                                 \
		.write = pinnacle_write_spi,                                                       \
		.seq_write = pinnacle_seq_write_spi,                                               \
		.read = pinnacle_read_spi,                                                         \
		.seq_read = pinnacle_seq_read_spi,                                                 \
	}

#define PINNACLE_DEFINE(inst)                                                                      \
	static const struct pinnacle_config pinnacle_config_##inst = {                             \
		COND_CODE_1(DT_INST_ON_BUS(inst, i2c), (PINNACLE_CONFIG_BUS_I2C(inst),), ())       \
		COND_CODE_1(DT_INST_ON_BUS(inst, spi), (PINNACLE_CONFIG_BUS_SPI(inst),), ())       \
		.dr_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, data_ready_gpios, {}),                   \
		.relative_mode = DT_INST_ENUM_IDX(inst, data_mode),                                \
		.sensitivity = DT_INST_ENUM_IDX(inst, sensitivity),                                \
		.idle_packets_count = DT_INST_PROP(inst, idle_packets_count),                      \
		.sleep_mode_enable = DT_INST_PROP(inst, sleep_mode_enable),                        \
		.clipping_enabled = DT_INST_PROP(inst, clipping_enable),                           \
		.active_range_x_min = DT_INST_PROP(inst, active_range_x_min),                      \
		.active_range_x_max = DT_INST_PROP(inst, active_range_x_max),                      \
		.active_range_y_min = DT_INST_PROP(inst, active_range_y_min),                      \
		.active_range_y_max = DT_INST_PROP(inst, active_range_y_max),                      \
		.scaling_enabled = DT_INST_PROP(inst, scaling_enable),                             \
		.resolution_x = DT_INST_PROP(inst, scaling_x_resolution),                          \
		.resolution_y = DT_INST_PROP(inst, scaling_y_resolution),                          \
		.invert_x = DT_INST_PROP(inst, invert_x),                                          \
		.invert_y = DT_INST_PROP(inst, invert_y),                                          \
		.primary_tap_enabled = DT_INST_PROP(inst, primary_tap_enable),                     \
		.swap_xy = DT_INST_PROP(inst, swap_xy),                                            \
		.calibration_delay_ms = DT_INST_PROP(inst, calibration_delay_ms),                  \
		.calibration_idle_ms = DT_INST_PROP(inst, calibration_idle_ms),                    \
		.init_retries = DT_INST_PROP(inst, init_retries),                                  \
		.watchdog_interval_ms = DT_INST_PROP(inst, watchdog_interval_ms),                  \
	};                                                                                         \
	static struct pinnacle_data pinnacle_data_##inst;                                          \
	DEVICE_DT_INST_DEFINE(inst, pinnacle_init, NULL, &pinnacle_data_##inst,                    \
			      &pinnacle_config_##inst, POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY,    \
			      NULL);                                                               \
	BUILD_ASSERT(DT_INST_PROP(inst, active_range_x_min) <                                      \
			     DT_INST_PROP(inst, active_range_x_max),                               \
		     "active-range-x-min must be less than active-range-x-max");                   \
	BUILD_ASSERT(DT_INST_PROP(inst, active_range_y_min) <                                      \
			     DT_INST_PROP(inst, active_range_y_max),                               \
		     "active_range-y-min must be less than active_range-y-max");                   \
	BUILD_ASSERT(DT_INST_PROP(inst, scaling_x_resolution) > 0,                                 \
		     "scaling-x-resolution must be positive");                                     \
	BUILD_ASSERT(DT_INST_PROP(inst, scaling_y_resolution) > 0,                                 \
		     "scaling-y-resolution must be positive");                                     \
	BUILD_ASSERT(DT_INST_PROP(inst, init_retries) > 0, "init-retries must be positive");

DT_INST_FOREACH_STATUS_OKAY(PINNACLE_DEFINE)
