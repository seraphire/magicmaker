// cdpress.h - how likely an occasion is to speak on a tap, and how much more
// likely it gets each time it doesn't. Pulled out of countdown.c so the rule
// can be tested on the host; countdown.c keeps the contest itself.
#pragma once

#define CD_STEP         20      // added per tap the countdown didn't play
#define CD_CAP          85      // never certain, so it keeps some surprise

// FAR DATES (Ben, 8 Dec 2026). More than CD_FAR_DAYS out, an occasion climbs
// by CD_FAR_STEP instead of CD_STEP, and its base plus pressure stops at
// CD_FAR_CAP. Before this every occasion climbed the same 20 a tap, so a
// birthday eight months off reached 65% after three quiet taps and beat
// Christmas eight days out (60%): the highest chance wins the contest. Far
// dates can still be coaxed out by tapping - that is what pressure is for -
// but a nearer date that comes up the same tap now wins.
#define CD_FAR_DAYS     90
#define CD_FAR_STEP      5
#define CD_FAR_CAP      30

// Pressure added to an occasion `days` away that did not speak this tap.
int cd_step(int days);

// The chance (0..CD_CAP) that an occasion `days` away speaks this tap, from its
// base for that distance, this band's bonus, and its accumulated pressure.
int cd_chance(int base, int bonus, int pressure, int days);
