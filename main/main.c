#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"

/* Log tag used across ESP_LOG* macros for filtering serial output. */
static const char *TAG = "METRONOME";

/*
 * Hardware pinout for the DOIT ESP32 DevKit V1 (30-pin).
 * Keep analog input on ADC1 so Wi-Fi/RF subsystems do not conflict with
 * readings.
 */
#define PIN_BUZZER_PWM                                                         \
  GPIO_NUM_25 /* LEDC PWM output -> 1 kOhm -> 2N3904 base */
#define PIN_LED_BEAT                                                           \
  GPIO_NUM_2 /* Normal beat LED (active high via series resistor) */
#define PIN_LED_ACCENT                                                         \
  GPIO_NUM_26 /* Downbeat / accent LED (beat 1 of each bar) */
#define PIN_BTN_START_STOP                                                     \
  GPIO_NUM_27 /* Tactile button to GND (internal pull-up enabled) */
#define PIN_BTN_MODE                                                           \
  GPIO_NUM_14 /* Meter toggle button to GND (4/4 -> 3/4 -> 2/4) */
#define ADC_POT_CHANNEL                                                        \
  ADC_CHANNEL_6 /* GPIO 34 = ADC1_CH6 (input-only, no internal pull) */

/* Tempo bounds, click pulse duration, and software debounce window. */
#define BPM_MIN 40  /* Lowest supported tempo in beats per minute */
#define BPM_MAX 240 /* Highest supported tempo in beats per minute */
#define CLICK_MS 12 /* Short pulse width for a crisp click without drone */
#define DEBOUNCE_US 180000 /* Ignore repeated button edges within 180 ms */

/* Event kinds pushed into the unified FreeRTOS event queue. */
typedef enum {
  EVT_BEAT = 0,       /* Periodic metronome tick from esp_timer */
  EVT_BTN_START_STOP, /* Toggle playback on/off */
  EVT_BTN_MODE,       /* Cycle time signature (4/4, 3/4, 2/4) */
} evt_type_t;

/* Queue payload carrying event type and hardware microsecond timestamp. */
typedef struct {
  evt_type_t type;
  int64_t time_us;
} app_event_t;

static QueueHandle_t s_evt_queue =
    NULL; /* Thread-safe ISR-to-task event buffer */
static esp_timer_handle_t s_beat_timer =
    NULL; /* Periodic timer driving BPM intervals */
static esp_timer_handle_t s_click_off_timer =
    NULL; /* One-shot timer turning off PWM & LEDs */

static adc_oneshot_unit_handle_t s_adc_handle =
    NULL; /* ADC1 oneshot driver handle */

/*
 * Shared metronome state accessed across ISRs, timer callbacks, and tasks.
 * Marked volatile to prevent register caching; consider queue-owned state as
 * the app grows.
 */
static volatile bool s_running = true;
static volatile int s_bpm = 120;
static volatile int s_beats_per_bar =
    4; /* Default 4/4; cycles through 3/4 and 2/4 */
static volatile int s_beat_idx =
    0; /* Zero-based beat index within current bar */

/*
 * GPIO interrupt service routine (ISR) for physical buttons.
 * Runs in IRAM; no logging, no blocking, and no debounce math here—only enqueue
 * + yield.
 */
static void IRAM_ATTR btn_isr_handler(void *arg) {
  uint32_t gpio_num = (uint32_t)(uintptr_t)arg;
  app_event_t evt = {
      .type =
          (gpio_num == PIN_BTN_START_STOP) ? EVT_BTN_START_STOP : EVT_BTN_MODE,
      .time_us = esp_timer_get_time(),
  };
  BaseType_t hp_task_woken = pdFALSE;
  xQueueSendFromISR(s_evt_queue, &evt, &hp_task_woken);
  if (hp_task_woken == pdTRUE) {
    portYIELD_FROM_ISR(); /* Request immediate context switch if a higher-prio
                             task woke */
  }
}

/*
 * One-shot timer callback that silences the buzzer and extinguishes beat/accent
 * LEDs. Executed in the esp_timer service context after CLICK_MS elapses.
 */
static void click_off_cb(void *arg) {
  (void)arg;
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
  gpio_set_level(PIN_LED_BEAT, 0);
  gpio_set_level(PIN_LED_ACCENT, 0);
}

/*
 * Periodic timer callback that emits a beat event into s_evt_queue.
 * Keeping audio/LED/logging work out of this callback prevents jitter and stack
 * pressure.
 */
static void beat_timer_cb(void *arg) {
  (void)arg;
  if (!s_running) {
    return;
  }
  app_event_t evt = {
      .type = EVT_BEAT,
      .time_us = esp_timer_get_time(),
  };
  BaseType_t hp_task_woken = pdFALSE;
  xQueueSendFromISR(s_evt_queue, &evt, &hp_task_woken);
  if (hp_task_woken == pdTRUE) {
    portYIELD_FROM_ISR();
  }
}

/*
 * Clamps BPM to [BPM_MIN, BPM_MAX], computes the microsecond period, and
 * restarts the periodic beat timer if playback is active. Note: restarting
 * resets beat phase.
 */
static void apply_bpm_timer(int bpm) {
  if (bpm < BPM_MIN)
    bpm = BPM_MIN;
  if (bpm > BPM_MAX)
    bpm = BPM_MAX;

  uint64_t period_us = 60000000ULL / (uint64_t)bpm;
  esp_timer_stop(s_beat_timer);
  if (s_running) {
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_beat_timer, period_us));
  }
}

/*
 * Starts a short PWM click and lights the indicators.
 * Accent beats use a higher pitch (1760 Hz) and also illuminate PIN_LED_ACCENT.
 */
static void trigger_click(bool accent) {
  uint32_t freq_hz = accent ? 1760 : 880;
  ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq_hz);
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0,
                128); /* ~50% duty at 8-bit depth */
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);

  gpio_set_level(PIN_LED_BEAT, 1);
  gpio_set_level(PIN_LED_ACCENT, accent ? 1 : 0);

  /* Restart off-timer so rapid tempo changes never leave the buzzer latched on.
   */
  esp_timer_stop(s_click_off_timer);
  ESP_ERROR_CHECK(esp_timer_start_once(s_click_off_timer, CLICK_MS * 1000ULL));
}

/*
 * Primary consumer task for beats and debounced button commands.
 * Blocks on xQueueReceive so it consumes zero CPU cycles while idle.
 */
static void metronome_task(void *arg) {
  (void)arg;
  app_event_t evt;
  int64_t last_start_stop_us = 0;
  int64_t last_mode_us = 0;

  while (true) {
    if (xQueueReceive(s_evt_queue, &evt, portMAX_DELAY) != pdTRUE) {
      continue;
    }

    switch (evt.type) {
    case EVT_BEAT: {
      if (!s_running)
        break;
      bool is_accent = (s_beat_idx == 0);
      trigger_click(is_accent);
      ESP_LOGI(TAG, "Beat %d/%d | BPM=%d%s", s_beat_idx + 1, s_beats_per_bar,
               s_bpm, is_accent ? " [ACCENT]" : "");
      s_beat_idx = (s_beat_idx + 1) % s_beats_per_bar;
      break;
    }
    case EVT_BTN_START_STOP: {
      /* Reject mechanical contact bounce using ISR-captured timestamps. */
      if (evt.time_us - last_start_stop_us < DEBOUNCE_US)
        break;
      last_start_stop_us = evt.time_us;

      s_running = !s_running;
      if (s_running) {
        s_beat_idx = 0; /* Align resume with a fresh downbeat */
        apply_bpm_timer(s_bpm);
        ESP_LOGI(TAG, "START (BPM=%d, %d/4)", s_bpm, s_beats_per_bar);
      } else {
        esp_timer_stop(s_beat_timer);
        click_off_cb(NULL);
        ESP_LOGI(TAG, "STOP");
      }
      break;
    }
    case EVT_BTN_MODE: {
      if (evt.time_us - last_mode_us < DEBOUNCE_US)
        break;
      last_mode_us = evt.time_us;

      /* Cycle meter through common simple signatures and reset bar phase. */
      if (s_beats_per_bar == 4)
        s_beats_per_bar = 3;
      else if (s_beats_per_bar == 3)
        s_beats_per_bar = 2;
      else
        s_beats_per_bar = 4;
      s_beat_idx = 0;
      ESP_LOGI(TAG, "Meter -> %d/4", s_beats_per_bar);
      break;
    }
    }
  }
}

/*
 * Background polling task for the tempo potentiometer on ADC1.
 * Averages 8 samples and applies a 2 BPM hysteresis band to reduce ADC jitter.
 */
static void pot_task(void *arg) {
  (void)arg;
  int last_bpm = -1;

  while (true) {
    int sum = 0;
    const int samples = 8;
    for (int i = 0; i < samples; i++) {
      int raw = 0;
      if (adc_oneshot_read(s_adc_handle, ADC_POT_CHANNEL, &raw) == ESP_OK) {
        sum += raw;
      }
    }
    int avg = sum / samples;
    int bpm = BPM_MIN + (avg * (BPM_MAX - BPM_MIN)) / 4095;

    if (bpm != last_bpm &&
        (bpm - s_bpm >= 2 || s_bpm - bpm >= 2 || last_bpm < 0)) {
      s_bpm = bpm;
      last_bpm = bpm;
      apply_bpm_timer(s_bpm);
    }

    vTaskDelay(pdMS_TO_TICKS(80));
  }
}

/*
 * Configures LED output GPIOs, falling-edge button interrupts with internal
 * pull-ups, and the LEDC PWM timer/channel used to drive the transistor buzzer
 * stage.
 */
static void init_gpio_and_ledc(void) {
  gpio_config_t out_conf = {
      .pin_bit_mask = (1ULL << PIN_LED_BEAT) | (1ULL << PIN_LED_ACCENT),
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  ESP_ERROR_CHECK(gpio_config(&out_conf));
  gpio_set_level(PIN_LED_BEAT, 0);
  gpio_set_level(PIN_LED_ACCENT, 0);

  gpio_config_t btn_conf = {
      .pin_bit_mask = (1ULL << PIN_BTN_START_STOP) | (1ULL << PIN_BTN_MODE),
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type =
          GPIO_INTR_NEGEDGE, /* Trigger on press when button shorts to GND */
  };
  ESP_ERROR_CHECK(gpio_config(&btn_conf));

  ESP_ERROR_CHECK(gpio_install_isr_service(0));
  ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_BTN_START_STOP, btn_isr_handler,
                                       (void *)(uintptr_t)PIN_BTN_START_STOP));
  ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_BTN_MODE, btn_isr_handler,
                                       (void *)(uintptr_t)PIN_BTN_MODE));

  /* Configure LEDC timer 0 for audible square-wave clicks. */
  ledc_timer_config_t ledc_timer = {
      .speed_mode = LEDC_LOW_SPEED_MODE,
      .duty_resolution = LEDC_TIMER_8_BIT,
      .timer_num = LEDC_TIMER_0,
      .freq_hz = 880,
      .clk_cfg = LEDC_AUTO_CLK,
  };
  ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

  /* Attach channel 0 to the buzzer driver pin, starting silent (duty = 0). */
  ledc_channel_config_t ledc_ch = {
      .gpio_num = PIN_BUZZER_PWM,
      .speed_mode = LEDC_LOW_SPEED_MODE,
      .channel = LEDC_CHANNEL_0,
      .intr_type = LEDC_INTR_DISABLE,
      .timer_sel = LEDC_TIMER_0,
      .duty = 0,
      .hpoint = 0,
  };
  ESP_ERROR_CHECK(ledc_channel_config(&ledc_ch));
}

/*
 * Initializes ADC1 in oneshot mode with 12 dB attenuation for full-scale 3.3 V
 * potentiometer travel on GPIO 34.
 */
static void init_adc(void) {
  adc_oneshot_unit_init_cfg_t unit_cfg = {
      .unit_id = ADC_UNIT_1,
  };
  ESP_ERROR_CHECK(adc_oneshot_unit_init(&unit_cfg, &s_adc_handle));

  adc_oneshot_chan_cfg_t chan_cfg = {
      .bitwidth = ADC_BITWIDTH_DEFAULT,
      .atten = ADC_ATTEN_DB_12,
  };
  ESP_ERROR_CHECK(
      adc_oneshot_config_channel(s_adc_handle, ADC_POT_CHANNEL, &chan_cfg));
}

/*
 * ESP-IDF application entry point: creates the event queue, initializes
 * hardware peripherals and timers, spawns FreeRTOS tasks, and starts the
 * initial beat timer.
 */
void app_main(void) {
  s_evt_queue = xQueueCreate(16, sizeof(app_event_t));
  configASSERT(s_evt_queue != NULL);

  init_gpio_and_ledc();
  init_adc();

  esp_timer_create_args_t beat_args = {
      .callback = &beat_timer_cb,
      .name = "beat_timer",
  };
  ESP_ERROR_CHECK(esp_timer_create(&beat_args, &s_beat_timer));

  esp_timer_create_args_t off_args = {
      .callback = &click_off_cb,
      .name = "click_off",
  };
  ESP_ERROR_CHECK(esp_timer_create(&off_args, &s_click_off_timer));

  /* Higher priority for metronome_task keeps beat/button responsiveness crisp.
   */
  xTaskCreate(metronome_task, "metronome_task", 4096, NULL, 10, NULL);
  xTaskCreate(pot_task, "pot_task", 3072, NULL, 4, NULL);

  apply_bpm_timer(s_bpm);
  ESP_LOGI(TAG, "Metronome ready: %d BPM, %d/4", s_bpm, s_beats_per_bar);
}
