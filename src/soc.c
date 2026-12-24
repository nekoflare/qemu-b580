// What's around the GPU on its chip: the sensors, limits of power, energy
// and fans, as a driver reads them of the power controller, by its mailbox's
// commands and by telemetry. After Linux's xe_hwmon.c, xe_vsec.c, xe_i2c.c
// and xe_device_sysfs.c. Temperatures are those of a real card that has
// little to do; watts are the board's, and energy goes on at that.
#include "gt.h"

/** Watts of the package and of the whole board when there's nothing to do; the most the board takes. Guesses. */
enum { PACKAGE_WATTS = 18, BOARD_WATTS = 35, MOST_WATTS = 190 };
/** Power is in eighths of a watt, energy in 2^-14 J (xe_hwmon.c, PWR_UNIT and ENERGY_UNIT). */
enum { ENABLED = 0x8000 };
/** °C: where it switches off, where it slows down, the same for video memory; and what sensors say: package, memory controllers, PCIe. */
static const u8 LIMITS[8] = {110, 100, 105, 90, 95};
static const u8 SENSORS[12] = {37, 37, 38, 38, 38, 38, 38, 38, 40, 40, 40, 40};

static u32 bytes(const u8 *b) { return b[0] | b[1] << 8 | b[2] << 16 | (u32)b[3] << 24; }

/** The mailbox's commands that have to do with that. false: it's none of them; else error is 0 or one of xe_pcode_api.h's. */
bool soc_command(struct card *c, u32 command, u32 sub, u32 what, u32 *data, u32 *error) {
  *error = 0;
  switch (command) {
  case 0x7c: // POWER_SETUP: limits of the board (6, 7) and of the package (8, 9): the lasting one, and the one for a short time.
    if (sub == 6 || sub == 8) {
      // (A real B580 has the second one of the board's alone.)
      data[0] = 0;
      data[1] = sub == 6 ? ENABLED | MOST_WATTS * 8 : 0;
      return true;
    }
    if (sub == 7 || sub == 9) {
      for (int i = 0; i < 2; i++)
        if ((data[i] & 0x7fff) > MOST_WATTS * 8)
          say(c, DANGER, "the power controller is told a limit of %u W for the %s: the board is made for %d", (data[i] & 0x7fff) / 8,
              sub == 7 ? "board" : "package", MOST_WATTS);
      return true;
    }
    if (sub == 4) {
      // I1, the peak that a moment may take: bit 31 says watts, not amperes, 10.6 bits. (A guess: a real one answers, and it isn't known what.)
      data[0] = BIT(31) | 2 * MOST_WATTS << 6;
      data[1] = 0;
      return true;
    }
    if (sub == 5) {
      if ((data[0] & 0xffff) >> 6 > 2 * MOST_WATTS) say(c, DANGER, "the power controller is told a peak of %u: the board is made for less", (data[0] & 0xffff) >> 6);
      return true;
    }
    *error = 4;
    return true;
  case 0x25: // THERMAL_INFO.
    if (sub == 0) data[0] = bytes(LIMITS), data[1] = bytes(LIMITS + 4);
    else if (sub == 1) data[0] = sizeof SENSORS, data[1] = 0;
    else if (sub == 2 && what < sizeof SENSORS / 4) data[0] = bytes(SENSORS + what * 4), data[1] = 0;
    else *error = sub == 2 ? 3 : 4;
    return true;
  case 0x7d: // FAN_SPEED_CONTROL: how many there are.
    if (sub == 4) data[0] = 2, data[1] = 0;
    else *error = 4;
    return true;
  case 0x5c: // LATE_BINDING: tables for fans and voltages that a driver may bring. None is wanted, none is there.
    if (sub == 0) data[0] = data[1] = 0;
    else if (sub == 1 || sub == 2) data[0] = data[1] = 0;
    else *error = 4;
    return true;
  default: return false;
  }
}

static u32 energy_read(struct card *c, struct reg *r) {
  const u32 watts = (u32)(uintptr_t)r->arg;
  return (u32)(now_ns(c) / 1000 * watts / 1000 * 16384 / 1000);
}

void soc_new(struct card *c) {
  // Which part of telemetry its window shows (xe_soc_remapper.c); there's only the power controller's here.
  reg(c, 0x280008, "SG_REMAP_INDEX1", 0, ONES);
  // Where the I2C bridge has something at its end, bits 7:0 of the first are 0xde (xe_i2c.h). Nothing is there.
  reg(c, 0x280164, "REG_SG_REMAP_ADDR_PREFIX", 0, 0);
  reg(c, 0x280168, "REG_SG_REMAP_ADDR_POSTFIX", 0, 0);
  // Whose telemetry it is: the power controller's, of this device (xe_vsec.c, xe_guid_decode()).
  reg(c, 0x35b004, "PUNIT_TELEMETRY_GUID", 0x1e2f8210, 0);
  struct reg *r = reg(c, 0x360230, "telemetry: energy of the package", 0, 0);
  r->read = energy_read;
  r->arg = (void *)(uintptr_t)PACKAGE_WATTS;
  r = reg(c, 0x360234, "telemetry: energy of the board", 0, 0);
  r->read = energy_read;
  r->arg = (void *)(uintptr_t)BOARD_WATTS;
  // Turns, counted: with little to do they stand still.
  reg(c, 0x138140, "BMG_FAN_1_SPEED", 0, 0);
  reg(c, 0x138170, "BMG_FAN_2_SPEED", 0, 0);
  reg(c, 0x1381a0, "BMG_FAN_3_SPEED", 0, 0);
  // Whether the link may be made slower (1:0 = 2: it can).
  reg(c, 0x138340, "BMG_PCIE_CAP", 0, 0);
}
