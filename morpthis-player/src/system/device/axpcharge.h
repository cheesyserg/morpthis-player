#ifndef AXPCHARGE_H
#define AXPCHARGE_H

#include <stdbool.h>

// Charging on a player whose AXP2101 PMIC is also its charger: the R1, which
// has no MP2731. The percentage limit in power.c needs the MP2731's node, so on
// this player there are two controls instead:
//
//   * the charge limit: target voltage 4.20 V instead of the stock 4.40 V
//     (REG64h). The charge tapers off and ends on its own at the lower
//     ceiling, around 80%; the charger itself is never switched off.
//   * the charge current: the maximum the charger may put into the battery,
//     in 100 mA steps from 100 to 1000 mA (the AXP2101's constant-current
//     steps). Set through the driver's power_supply property, so its cache and
//     sysfs readings follow the setting.
//
// The voltage switch is asserted again every few seconds from the power tick;
// the charge current is re-asserted with it.

// True on a player charged by the PMIC alone: by the model table when
// system-info.json names one, otherwise by the MP2731's node being absent.
// Decides which controls the Power page shows.
bool axpcharge_applies(void);

// Applies the voltage switch and the charge-current limit at once. The current
// is clamped to the charger's 100..1000 mA range; 0 leaves the driver's value
// alone. Does nothing where axpcharge_applies() is false.
void axpcharge_set(bool limit_voltage, int charge_current_ma);

// Re-asserts the switches, at most every few seconds. Called from the power
// tick.
void axpcharge_tick(void);

// True while the voltage cap is on and the PMIC reports the charge as done:
// the cable is in and nothing more goes into the battery. As of the last tick.
bool axpcharge_holding(void);

#endif /* AXPCHARGE_H */
