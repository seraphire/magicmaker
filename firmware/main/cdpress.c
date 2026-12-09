#include "cdpress.h"

// See cdpress.h. "Far" is decided on the same distance the contest uses: days
// to the date, positive ahead. Counting up after a date (negative) is near.
static int far(int days) { return days > CD_FAR_DAYS; }

int cd_step(int days) { return far(days) ? CD_FAR_STEP : CD_STEP; }

int cd_chance(int base, int bonus, int pressure, int days)
{
    // The far cap holds what the OCCASION has earned (its base and its
    // pressure), not this band's own bonus: "this card hasn't heard it today"
    // and the band's "always" mode are choices about the band, and they still
    // count in full on top.
    int earned = base + pressure;
    if (far(days) && earned > CD_FAR_CAP) earned = CD_FAR_CAP;
    int p = earned + bonus;
    return p > CD_CAP ? CD_CAP : p;
}
