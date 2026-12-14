// wheel.c
// Differential-drive wheel control using ESP-IDF LEDC PWM and GPIO for direction

#include "wheel.h"

#include "driver/ledc.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include <stdint.h>

// Pin definitions (as requested)
#define WHEEL_PWM_L_GPIO GPIO_NUM_12
#define WHEEL_DIR_L_GPIO GPIO_NUM_13
#define WHEEL_PWM_R_GPIO GPIO_NUM_2
#define WHEEL_DIR_R_GPIO GPIO_NUM_14

// LEDC configuration
// Use high-speed mode, timer0, 8-bit resolution, ~10 kHz frequency
static const ledc_mode_t ledc_mode = LEDC_HIGH_SPEED_MODE;
static const ledc_timer_t ledc_timer = LEDC_TIMER_1;
static const ledc_channel_t ledc_channel_l = LEDC_CHANNEL_0;
static const ledc_channel_t ledc_channel_r = LEDC_CHANNEL_1;
static const int ledc_frequency = 10000; // 10 kHz
static const ledc_timer_bit_t ledc_resolution = LEDC_TIMER_8_BIT; // 0-255 duty

void wheel_init(void) {
  // configure GPIOs for direction outputs
  gpio_config_t io_conf = {
      .intr_type = GPIO_INTR_DISABLE,
      .mode = GPIO_MODE_OUTPUT,
      .pin_bit_mask = (1ULL << WHEEL_DIR_L_GPIO) | (1ULL << WHEEL_DIR_R_GPIO) | (1ULL << WHEEL_PWM_L_GPIO) | (1ULL << WHEEL_PWM_R_GPIO),
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .pull_up_en = GPIO_PULLUP_DISABLE,
  };
  gpio_config(&io_conf);

  // configure LEDC timer
  ledc_timer_config_t timer_conf = {
      .speed_mode = ledc_mode,
      .duty_resolution = ledc_resolution,
      .timer_num = ledc_timer,
      .freq_hz = ledc_frequency,
      .clk_cfg = LEDC_AUTO_CLK,
  };
  ledc_timer_config(&timer_conf);

  // configure left channel
  ledc_channel_config_t ch_l = {
      .speed_mode = ledc_mode,
      .channel = ledc_channel_l,
      .timer_sel = ledc_timer,
      .intr_type = LEDC_INTR_DISABLE,
      .gpio_num = WHEEL_PWM_L_GPIO,
      .duty = 0,
      .hpoint = 0,
  };
  ledc_channel_config(&ch_l);

  // configure right channel
  ledc_channel_config_t ch_r = {
      .speed_mode = ledc_mode,
      .channel = ledc_channel_r,
      .timer_sel = ledc_timer,
      .intr_type = LEDC_INTR_DISABLE,
      .gpio_num = WHEEL_PWM_R_GPIO,
      .duty = 0,
      .hpoint = 0,
  };
  ledc_channel_config(&ch_r);

  // make sure motors are stopped initially
  gpio_set_level(WHEEL_DIR_L_GPIO, 0);
  gpio_set_level(WHEEL_DIR_R_GPIO, 0);
  ledc_set_duty(ledc_mode, ledc_channel_l, 0);
  ledc_update_duty(ledc_mode, ledc_channel_l);
  ledc_set_duty(ledc_mode, ledc_channel_r, 0);
  ledc_update_duty(ledc_mode, ledc_channel_r);
}

// internal helper: clamp integer
static inline int clamp_int(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

void wheel_update(wheel_dir_t dir, int steering, int speed) {
  // clamp steering
  steering = clamp_int(steering, -100, 100);

  // clamp speed to 0..100
  speed = clamp_int(speed, 0, 100);

  // base speed percentage (0..100) where 0 is stop. For this API direction
  // indicates forward/backward; we map that to direction GPIO levels.
  // For simplicity, when dir==WHEEL_STOP we'll set 0 duty on both channels.
  if (dir == WHEEL_STOP) {
    // set direction to forward (arbitrary) and zero duty
    gpio_set_level(WHEEL_DIR_L_GPIO, 0);
    gpio_set_level(WHEEL_DIR_R_GPIO, 0);
    ledc_set_duty(ledc_mode, ledc_channel_l, 0);
    ledc_update_duty(ledc_mode, ledc_channel_l);
    ledc_set_duty(ledc_mode, ledc_channel_r, 0);
    ledc_update_duty(ledc_mode, ledc_channel_r);
    return;
  }

  // Determine direction pin level for each motor. For H-bridge with a single
  // direction pin per motor, 0 = forward, 1 = backward (or vice versa). We'll
  // choose: WHEEL_FORWARD -> level 0, WHEEL_BACKWARD -> level 1.
  int dir_level = (dir == WHEEL_BACKWARD) ? 1 : 0;

  // Steering represents a differential percent added to left and subtracted
  // from right. steering=+100 => left full+100, right full-100 (clamped).

  int left_percent = speed + speed*steering / 100;
  int right_percent = speed - speed*steering / 100;

  // clamp to 0..speed
  left_percent = clamp_int(left_percent, 0, speed);
  right_percent = clamp_int(right_percent, 0, speed);

  if (dir_level == 1) {
    // swap for backward direction
    right_percent = 100 - right_percent;
    left_percent = 100 - left_percent;
  }

  // convert percent (0..100) to duty (0..255)
  int max_duty = (1 << ledc_resolution) - 1; // 255 for 8-bit
  // convert percent (0..speed) to duty (0..max_duty)
  int left_duty = (left_percent * max_duty) / 100;
  int right_duty = (right_percent * max_duty) / 100;

  gpio_set_level(WHEEL_DIR_L_GPIO, dir_level);
  gpio_set_level(WHEEL_DIR_R_GPIO, dir_level);
  ledc_set_duty(ledc_mode, ledc_channel_l, left_duty);
  ledc_update_duty(ledc_mode, ledc_channel_l);
  ledc_set_duty(ledc_mode, ledc_channel_r, right_duty);
  ledc_update_duty(ledc_mode, ledc_channel_r);
}
