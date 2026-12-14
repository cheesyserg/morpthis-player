#include "axpcharge.h"

#include "src/system/core/config.h"
#include "src/system/device/sysinfo.h"

#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define MP2731_NODE "/sys/class/power_supply/mp2731-charger"

bool axpcharge_applies(void) {
	static int answer = -1;
	if (answer < 0) {
		const sysinfo_model_t *model = sysinfo_model();
		answer = model ? model->pmic_charger : access(MP2731_NODE, F_OK) != 0;
	}
	return answer != 0;
}

#ifdef HOST_BUILD

// The simulator has no PMIC: the switches are shown and saved, nothing more.
void axpcharge_set(bool limit_voltage, bool limit_current) {
	(void)limit_voltage;
	(void)limit_current;
}
void axpcharge_tick(void) {}
bool axpcharge_holding(void) { return false; }

#else

#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <sys/ioctl.h>

#define AXP_BUS "/dev/i2c-0"
#define AXP_ADDR 0x34

// REG01h[2:0], charging status: 4 is "charge done".
#define AXP_REG_STATUS 0x01
#define AXP_STATUS_DONE 4

// The charge current is the AXP2101's constant charge current, but it is set
// through the kernel driver's power_supply property rather than by poking
// REG62h behind its back. The driver keeps its own cached value and rewrites
// the register PLUG_SETTLE seconds after a cable arrives; a raw register write
// is invisible to it, gets undone at plug-settle, and leaves "current_now" and
// "constant_charge_current_max" still reporting the old current. The property
// updates that cache and tells the driver the cap is deliberate.
#define AXP_USB_CURRENT_NODE "/sys/class/power_supply/usb/constant_charge_current_max"
#define AXP_USB_INPUT_NODE "/sys/class/power_supply/usb/charge_control_limit_max"

#define AXP_CHARGE_CURRENT_CAP_MA 500

// The charge current found before the cap first lowered it, in mA. A new key
// rather than the old register-selector one (axp_charge_current): the value
// here is a current the sysfs interface understands, not a REG62h field.
#define CURRENT_KEY "axp_charge_current_ma"

// REG64h[2:0], charge target voltage: 1 4.00 V, 2 4.10 V, 3 4.20 V, 4 4.35 V,
// 5 4.40 V. The R1's axp2101.sh loads the driver with
// charge_voltage_limit=4400, which the driver writes here at every boot.
#define AXP_REG_VOLTAGE 0x64
#define AXP_VOLTAGE_MASK 0x07u
#define AXP_VOLTAGE_CAP 3u
#define AXP_VOLTAGE_STOCK 5u

// How often the tick re-asserts the switches, and retries after a failure.
#define REASSERT_MS 5000

static bool configured;
static bool want_voltage, want_current;
static bool holding;
static long long next_ms;

// The voltage to go back to: the register as first found, unless it already
// held the cap, left there by an earlier run.
static uint8_t voltage_stock = AXP_VOLTAGE_STOCK;
static bool voltage_seen;

static long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool read_long_node(const char *path, long *out) {
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	long value = -1;
	bool ok = fscanf(f, "%ld", &value) == 1 && value >= 0;
	fclose(f);
	if (ok) {
		*out = value;
	}
	return ok;
}

static bool write_long_node(const char *path, long value) {
	FILE *f = fopen(path, "w");
	if (!f) {
		return false;
	}
	bool ok = fprintf(f, "%ld\n", value) > 0;
	ok = fclose(f) == 0 && ok;
	return ok;
}

// One SMBus byte transfer. I2C_SLAVE_FORCE because the PMIC's own driver holds
// the address.
static bool xfer(uint8_t reg, uint8_t *value, bool write) {
	int fd = open(AXP_BUS, O_RDWR);
	if (fd < 0) {
		return false;
	}
	bool ok = false;
	if (ioctl(fd, I2C_SLAVE_FORCE, AXP_ADDR) >= 0) {
		union i2c_smbus_data data;
		data.byte = write ? *value : 0;
		struct i2c_smbus_ioctl_data args = {
			.read_write = write ? I2C_SMBUS_WRITE : I2C_SMBUS_READ,
			.command = reg,
			.size = I2C_SMBUS_BYTE_DATA,
			.data = &data,
		};
		if (ioctl(fd, I2C_SMBUS, &args) >= 0) {
			if (!write) {
				*value = data.byte;
			}
			ok = true;
		}
	}
	close(fd);
	return ok;
}

static bool axp_read(uint8_t reg, uint8_t *value) { return xfer(reg, value, false); }
static bool axp_write(uint8_t reg, uint8_t value) { return xfer(reg, &value, true); }

// Writes `target` into the bits of `mask`, keeping the others, and reads it
// back.
static bool set_field(uint8_t reg, uint8_t mask, uint8_t target) {
	uint8_t v;
	if (!axp_read(reg, &v)) {
		return false;
	}
	if ((v & mask) == target) {
		return true;
	}
	if (!axp_write(reg, (uint8_t)((v & ~mask) | target)) || !axp_read(reg, &v)) {
		return false;
	}
	return (v & mask) == target;
}

// On: a charge current above the cap is saved, then lowered through the
// driver's property; one already at or below it is left. Off: the saved
// current is put back, so a player that never used the switch keeps its own.
static bool apply_current(void) {
	long current = 0;
	if (!read_long_node(AXP_USB_CURRENT_NODE, &current)) {
		return false;
	}

	long saved = config_get_int("power", CURRENT_KEY, -1);

	if (want_current) {
		if (current <= AXP_CHARGE_CURRENT_CAP_MA) {
			return true;
		}
		if (saved < 0) {
			saved = current;
			config_set_int("power", CURRENT_KEY, saved);
			config_save();
		}
		return write_long_node(AXP_USB_CURRENT_NODE, AXP_CHARGE_CURRENT_CAP_MA);
	}

	if (saved < 0) {
		return true; // the switch was never used: leave the driver's value alone
	}
	if (current == saved) {
		return true;
	}
	return write_long_node(AXP_USB_CURRENT_NODE, saved);
}

static bool apply_voltage(void) {
	uint8_t v;
	if (!axp_read(AXP_REG_VOLTAGE, &v)) {
		return false;
	}
	if (!voltage_seen) {
		voltage_seen = true;
		if ((v & AXP_VOLTAGE_MASK) != AXP_VOLTAGE_CAP) {
			voltage_stock = v & AXP_VOLTAGE_MASK;
		}
	}
	return set_field(AXP_REG_VOLTAGE, AXP_VOLTAGE_MASK, want_voltage ? AXP_VOLTAGE_CAP : voltage_stock);
}

static bool apply(void) {
	bool ok = apply_voltage();
	ok = apply_current() && ok;

	uint8_t status;
	holding = want_voltage && axp_read(AXP_REG_STATUS, &status) && (status & 7u) == AXP_STATUS_DONE;
	return ok;
}

// What the PMIC holds, once, so the log says what the switches started from.
static void log_first_contact(void) {
	static bool done;
	if (done) {
		return;
	}
	done = true;
	uint8_t volt;
	long current = 0, input = 0;
	if (!axp_read(AXP_REG_VOLTAGE, &volt) || !read_long_node(AXP_USB_CURRENT_NODE, &current)) {
		printf("axpcharge: no charge-current control on %s at 0x%02x\n", AXP_BUS, AXP_ADDR);
		return;
	}
	read_long_node(AXP_USB_INPUT_NODE, &input);
	printf("axpcharge: found REG64h=0x%02x, charge current %ld mA, input limit %ld mA\n", volt, current, input);
}

void axpcharge_set(bool limit_voltage, bool limit_current) {
	if (!axpcharge_applies()) {
		return;
	}
	log_first_contact();
	configured = true;
	want_voltage = limit_voltage;
	want_current = limit_current;
	bool ok = apply();
	next_ms = now_ms() + REASSERT_MS;
	printf("axpcharge: charge limit %s, 500 mA limit %s%s\n", want_voltage ? "on" : "off",
		   want_current ? "on" : "off", ok ? "" : " (the PMIC did not take it, retrying)");
}

void axpcharge_tick(void) {
	if (!configured || now_ms() < next_ms) {
		return;
	}
	next_ms = now_ms() + REASSERT_MS;
	apply();
}

bool axpcharge_holding(void) { return holding; }

#endif /* HOST_BUILD */
