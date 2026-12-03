// Engine / fuel map for GT6 (not in the original game): maps 1-6, 1 = stock power and fuel use, 6 = about 85% power
// and 65% fuel use. Adjustable during a race. See fuelmap.cpp for how the factors reach the game.
#pragma once

constexpr int FUELMAP_MIN = 1, FUELMAP_MAX = 6;

void fuelmap_init();  // after hud_init and opponents_init (it chains the same race widget)

int gt6_fuelmap_get();        // 1..6
void gt6_fuelmap_set(int m);  // clamped to 1..6; takes effect within a frame
void gt6_fuelmap_step(int d); // +1 / -1
float gt6_fuelmap_power();    // power factor of the current map (1.00 .. 0.85)
float gt6_fuelmap_fuel();     // fuel-use factor of the current map (1.00 .. 0.65)
float gt6_fuelmap_power_of(int m);
float gt6_fuelmap_fuel_of(int m);
// Host microseconds of the last change (for a brief on-screen note), 0 if none yet.
unsigned long long gt6_fuelmap_changed_us();
// True while a race with a local player is running (the map applies only then).
bool gt6_fuelmap_in_race();
// Controls: F7 map down, F8 map up (while the game window has the keyboard), polled in the race.
