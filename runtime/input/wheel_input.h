// Wheel, pedals and shifter: reads any number of DirectInput devices (each axis and button can come
// from a different USB device), merges them and hands GT6 one emulated Logitech G27 (hle/cellUsbd.cpp).
#pragma once
#include "core/common.h"

// False unless wheel_enabled=1 in gt6-launcher.ini (or GT6_WHEEL=1): the game then sees no wheel.
bool wheel_input_enabled();
// Starts the device polling thread (safe to call more than once).
void wheel_input_start();
// The device the steering is bound to is connected (a wheelbase can be switched on after the game starts).
bool wheel_input_steering_connected();
// The 11-byte G27 input report for the current state of the devices.
void wheel_input_report(u8 report[11]);
// An output report the game sent to the wheel (the force commands).
void wheel_input_output(const u8* data, u32 len);
