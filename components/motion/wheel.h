// wheel.h
// Simple differential-drive wheel interface

#ifndef WHEEL_H
#define WHEEL_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  WHEEL_FORWARD = 0,
  WHEEL_BACKWARD = 1,
  WHEEL_STOP = 2,
} wheel_dir_t;

// Initialize GPIOs and PWM for wheels. Safe to call once at startup.
void wheel_init(void);

// Update wheel motion state.
// dir: WHEEL_FORWARD, WHEEL_BACKWARD or WHEEL_STOP
// steering: -100 .. 100 (percent). The implementation keeps the difference
// in duty cycle (left - right) equal to `steering` while clamping each
// motor duty to the 0..base_percent range. Positive steering means left > right.
// base_percent: 0..100 maximum percent of full speed to apply ("speed" field).
void wheel_update(wheel_dir_t dir, int steering, int base_percent);

#ifdef __cplusplus
}
#endif

#endif // WHEEL_H
