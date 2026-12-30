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

static const char *TAG = "METRONOME";

// Железо (DOIT ESP32 DevKit V1)
#define PIN_BUZZER_PWM GPIO_NUM_25     // База 2N3904 через 1 кОм
#define PIN_LED_BEAT GPIO_NUM_2        // Обычная доля
#define PIN_LED_ACCENT GPIO_NUM_26     // Сильная доля (1-я в такте)
#define PIN_BTN_START_STOP GPIO_NUM_27 // Кнопка Start/Stop (на GND)
#define PIN_BTN_MODE GPIO_NUM_14       // Кнопка смены размера такта (на GND)
#define ADC_POT_CHANNEL ADC_CHANNEL_6  // GPIO 34 = ADC1_CH6

// Диапазон темпа и клика
#define BPM_MIN 40
#define BPM_MAX 240
#define CLICK_MS 12
#define DEBOUNCE_US 180000 // 180 мс

typedef enum {
  EVT_BEAT = 0,
  EVT_BTN_START_STOP,
  EVT_BTN_MODE,
} evt_type_t;

typedef struct {
  evt_type_t type;
  int64_t time_us;
} app_event_t;

static QueueHandle_t s_evt_queue = NULL;
static esp_timer_handle_t s_beat_timer = NULL;
static esp_timer_handle_t s_click_off_timer = NULL;

static adc_oneshot_unit_handle_t s_adc_handle = NULL;

static volatile bool s_running = true;
static volatile int s_bpm = 120;
static volatile int s_beats_per_bar =
    4; // 4/4 по умолчанию, по кнопке 3/4 или 2/4
static volatile int s_beat_idx = 0;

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
    portYIELD_FROM_ISR();
  }
}

static void click_off_cb(void *arg) {
  (void)arg;
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
  gpio_set_level(PIN_LED_BEAT, 0);
  gpio_set_level(PIN_LED_ACCENT, 0);
}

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

static void trigger_click(bool accent) {
  uint32_t freq_hz = accent ? 1760 : 880;
  ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq_hz);
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 128);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);

  gpio_set_level(PIN_LED_BEAT, 1);
  gpio_set_level(PIN_LED_ACCENT, accent ? 1 : 0);

  esp_timer_stop(s_click_off_timer);
  ESP_ERROR_CHECK(esp_timer_start_once(s_click_off_timer, CLICK_MS * 1000ULL));
}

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
      if (evt.time_us - last_start_stop_us < DEBOUNCE_US)
        break;
      last_start_stop_us = evt.time_us;

      s_running = !s_running;
      if (s_running) {
        s_beat_idx = 0;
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
      .intr_type = GPIO_INTR_NEGEDGE,
  };
  ESP_ERROR_CHECK(gpio_config(&btn_conf));

  ESP_ERROR_CHECK(gpio_install_isr_service(0));
  ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_BTN_START_STOP, btn_isr_handler,
                                       (void *)(uintptr_t)PIN_BTN_START_STOP));
  ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_BTN_MODE, btn_isr_handler,
                                       (void *)(uintptr_t)PIN_BTN_MODE));

  ledc_timer_config_t ledc_timer = {
      .speed_mode = LEDC_LOW_SPEED_MODE,
      .duty_resolution = LEDC_TIMER_8_BIT,
      .timer_num = LEDC_TIMER_0,
      .freq_hz = 880,
      .clk_cfg = LEDC_AUTO_CLK,
  };
  ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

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

  xTaskCreate(metronome_task, "metronome_task", 4096, NULL, 10, NULL);
  xTaskCreate(pot_task, "pot_task", 3072, NULL, 4, NULL);

  apply_bpm_timer(s_bpm);
  ESP_LOGI(TAG, "Metronome ready: %d BPM, %d/4", s_bpm, s_beats_per_bar);
}
