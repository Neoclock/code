#include "display_driver.h"
#include "esp_err.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include <time.h>
#include <sys/time.h>
#include "nvs_flash.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "ds1302.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "wifi.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "protocol_examples_common.h"

display_t display = {};
ds1302_t device = {};
SemaphoreHandle_t display_mutex;

SemaphoreHandle_t alarm_mutex;
enum {
	RING_NONE,
	RING_ALARM,
	RING_TIMER
} alarm_ring_state = RING_NONE;
int alarm_min = -1;
int alarm_hour = -1;
bool alarm_stopped = false;
bool clock_mode = 0;
bool last_clock_mode = 0;

int64_t timer_stop = -1;
bool timer_stopped = false;

const char *default_ssid = CONFIG_EXAMPLE_WIFI_SSID;
const char *default_password = CONFIG_EXAMPLE_WIFI_PASSWORD;

#define DS_CLK 19
#define DS_IO 18
#define DS_RST 5

#define ALARM_PIN 15

#define BUTTON_BLACK_PIN   25
#define BUTTON_RED_PIN    32
#define BUTTON_YELLOW_PIN 33

#define DS1302_SETTINGS_MAGIC1 0xDE
#define DS1302_SETTINGS_MAGIC2 0xAD

typedef enum {
	MODE_NORMAL,
	MODE_SETTINGS_SEL,
	MODE_ALARM_SET,
	MODE_TIME_SET,
	MODE_WIFI_SET,
	MODE_SECS,
	MODE_TIMER
} clk_mode_t;

void display_process(void *) {
	while(1)
	{
		xSemaphoreTake(display_mutex, portMAX_DELAY);
		display_show(&display);
		xSemaphoreGive(display_mutex);
		//vTaskDelay(pdMS_TO_TICKS(500));
	}
}

void time_sync_callback(struct timeval *tv) {
	struct tm tim;
	localtime_r(&tv->tv_sec, &tim);
	ESP_LOGI("time_update", "sec: %i", tim.tm_sec);
	ESP_LOGI("time_update", "min: %i", tim.tm_min);
	ESP_LOGI("time_update", "hour: %i", tim.tm_hour);
	ds1302_set_time(&device, &tim, 0);
}

void display_time(struct tm *ts) {
	display_panel_text_t panel_text;
	display_tube_text_t tube_text;
	snprintf(panel_text, 5, "%02i%02i", ts->tm_hour, ts->tm_min);
	snprintf(tube_text, 17, "%02i.%02i.%04i", 
			ts->tm_mday, ts->tm_mon+1, ts->tm_year+1900);
	xSemaphoreTake(display_mutex, portMAX_DELAY);
	display_panel_set_text(&display.panel, panel_text);
	display_tube_set_text(&display.tube, tube_text);
	display_panel_set_mnemonic(&display.panel, ts->tm_sec&1, 
			DISPLAY_PANEL_MNEMONIC_UDOT | DISPLAY_PANEL_MNEMONIC_LDOT);
	display_panel_set_mnemonic(&display.panel, alarm_min >= 0,
			DISPLAY_PANEL_MNEMONIC_CLOCK);
	xSemaphoreGive(display_mutex);
}

// Return true on release
bool is_button_pressed(int button) {
	static bool button_states[3] = {};
	int button_id = 0;
	switch(button) {
		case BUTTON_YELLOW_PIN: button_id = 0; break;
		case BUTTON_RED_PIN: button_id = 1; break;
		case BUTTON_BLACK_PIN: button_id = 2; break;
		default: assert(0);
	}
	if (gpio_get_level(button)) {
		if (button_states[button_id]) return false;
		else {
			button_states[button_id] = true;
			return false;
		}
	} else {
		if (!button_states[button_id]) return false;
		else {
			button_states[button_id] = false;
			return true;
		}
	}
}

void save_clock_settings() {
	uint8_t ds1302_ram[31] = {
		DS1302_SETTINGS_MAGIC1,
		DS1302_SETTINGS_MAGIC2,
		(alarm_hour >= 0) ? alarm_hour : 0xff,
		(alarm_min  >= 0) ? alarm_min  : 0xff,
		clock_mode
	};
	ds1302_write_burst(&device, ds1302_ram, REGION_RAM);
}

void load_clock_settings() {
	uint8_t ds1302_ram[31] = {};
	ds1302_read_burst(&device, ds1302_ram, REGION_RAM);
	if (ds1302_ram[0] == DS1302_SETTINGS_MAGIC1 && 
		ds1302_ram[1] == DS1302_SETTINGS_MAGIC2) {
		if (ds1302_ram[2] < 24) alarm_hour = ds1302_ram[2];
		else alarm_hour = -1;
		if (ds1302_ram[3] < 60) alarm_min = ds1302_ram[3];
		else alarm_min = -1;
		if (ds1302_ram[4]) clock_mode = 1;
		else clock_mode = 0;
	} else {
		alarm_hour = -1;
		alarm_min = -1;
		clock_mode = 0;
		ESP_LOGI("alarm_settings", "Bad magics in ram, probably reset");
	}
}

clk_mode_t process_settings_select() {
	display_panel_text_t panel_text = "    ";
	display_tube_text_t tube_text = "SEttInGS";
	xSemaphoreTake(display_mutex, portMAX_DELAY);
	display_tube_set_mnemonic(&display.tube, 1,
			DISPLAY_TUBE_MNEMONIC_MINUS);
	display_panel_set_mnemonic(&display.panel, 0,
			DISPLAY_PANEL_MNEMONIC_LDOT |
			DISPLAY_PANEL_MNEMONIC_UDOT);
	display_panel_set_text(&display.panel, panel_text);
	display_tube_set_text(&display.tube, tube_text);
	xSemaphoreGive(display_mutex);
	if (is_button_pressed(BUTTON_YELLOW_PIN)) {
		return MODE_TIME_SET;
	} else if (is_button_pressed(BUTTON_BLACK_PIN)) {
		return MODE_ALARM_SET;
	} else if (is_button_pressed(BUTTON_RED_PIN)) {
		return MODE_WIFI_SET;
	} else {
		return MODE_SETTINGS_SEL;
	}
}

clk_mode_t process_alarm_settings() {
	static int alarm_state = 2;
	static int temp_alarm_hour = 0;
	static int temp_alarm_min = 0;
	if (alarm_state == 2) {
		if (alarm_hour >= 0) alarm_state = 1;
		else alarm_state = 0;
		//temp_alarm_hour = alarm_hour;
		//temp_alarm_min = alarm_min;
		if (temp_alarm_hour < 0) temp_alarm_hour = 0;
		if (temp_alarm_min < 0) temp_alarm_min = 0;
	}
	static bool blink_state = false;
	int clk_mode = MODE_ALARM_SET;
	static enum {
		ALRM_HOURS,
		ALRM_MINUTES,
		ALRM_ALARM
	} setting_pos = ALRM_HOURS;
	display_panel_text_t panel_text;
	display_tube_text_t tube_text;
	snprintf(panel_text, 5, "%02i%02i", temp_alarm_hour, temp_alarm_min);
	snprintf(tube_text, 17, "  ALAr  ");
	bool alarm_display = alarm_state;
	switch(setting_pos) {
		case ALRM_HOURS: {
			if (blink_state) {
				panel_text[0] = ' ';
				panel_text[1] = ' ';
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) temp_alarm_hour -= 1;
			if (is_button_pressed(BUTTON_BLACK_PIN)) temp_alarm_hour += 1;
			if (temp_alarm_hour < 0) temp_alarm_hour = 23;
			else if (temp_alarm_hour > 23) temp_alarm_hour = 0;
			if (is_button_pressed(BUTTON_RED_PIN)) setting_pos = ALRM_MINUTES;
		}
		break;
		case ALRM_MINUTES: {
			if (blink_state) {
				panel_text[2] = ' ';
				panel_text[3] = ' ';
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) temp_alarm_min -= 1;
			if (is_button_pressed(BUTTON_BLACK_PIN)) temp_alarm_min += 1;
			if (temp_alarm_min < 0) temp_alarm_min = 59;
			else if (temp_alarm_min > 59) temp_alarm_min = 0;
			if (is_button_pressed(BUTTON_RED_PIN)) setting_pos = ALRM_ALARM;
		}
		break;
		case ALRM_ALARM: {
			if (blink_state) {
				alarm_display = false;
			} else {
				alarm_display = true;
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) alarm_state = !alarm_state;
			if (is_button_pressed(BUTTON_BLACK_PIN)) alarm_state = !alarm_state;
			if (!alarm_state) alarm_display = false;
			if (is_button_pressed(BUTTON_RED_PIN)) {
				clk_mode = MODE_NORMAL;
				setting_pos = ALRM_HOURS;
				alarm_stopped = false;
				alarm_min = temp_alarm_min;
				alarm_hour = temp_alarm_hour;
				if (!alarm_state) {
					alarm_hour = -1;
					alarm_min = -1;
				}
				alarm_state = 2;
				save_clock_settings();
			}
		}
		break;
		default:
		assert(0);
	}
	xSemaphoreTake(display_mutex, portMAX_DELAY);
	display_panel_set_mnemonic(&display.panel, alarm_display,
			DISPLAY_PANEL_MNEMONIC_CLOCK);
	display_tube_set_mnemonic(&display.tube, clk_mode,
			DISPLAY_TUBE_MNEMONIC_MINUS);
	display_panel_set_text(&display.panel, panel_text);
	display_tube_set_text(&display.tube, tube_text);
	xSemaphoreGive(display_mutex);
	blink_state = !blink_state;
	return clk_mode;
}

void fix_day(struct tm *ts) {
	int month_sizes[12] = {
		31, (ts->tm_year%4 == 0) ? 29 : 28, 31, 30,
		31, 30, 31, 31,
		30, 31, 30, 31
	};
	if (ts->tm_mday > month_sizes[ts->tm_mon]) {
		ts->tm_mday = 1;
	} else if (ts->tm_mday < 1) {
		ts->tm_mday = month_sizes[ts->tm_mon];
	}
}

clk_mode_t process_clock_settings() {
	static bool blink_state = false;
	static int mode_state = 2;
	int clk_mode = MODE_TIME_SET;
	static enum {
		CLOCK_MODE,
		CLOCK_HOURS,
		CLOCK_MINUTES,
		CLOCK_YEAR,
		CLOCK_MONTH,
		CLOCK_DAY
	} setting_pos = CLOCK_MODE;
	static struct tm clk_conf = {};
	display_panel_text_t panel_text;
	display_tube_text_t tube_text;
	snprintf(panel_text, 5, "%02i%02i", clk_conf.tm_hour, clk_conf.tm_min);
	snprintf(tube_text, 17, "%02i.%02i.%04i", 
			clk_conf.tm_mday, clk_conf.tm_mon+1, clk_conf.tm_year+1900);
	switch(setting_pos) {
		case CLOCK_MODE: {
			if (mode_state == 2) mode_state = clock_mode;
			if (mode_state == 0) {
				strncpy(panel_text, "AUtO", 5);
			} else {
				strncpy(panel_text, "CUSt", 5);
			}
			strncpy(tube_text, "  CLOC  ", 9);
			if (is_button_pressed(BUTTON_YELLOW_PIN)) mode_state = !mode_state;
			if (is_button_pressed(BUTTON_BLACK_PIN)) mode_state = !mode_state;
			if (is_button_pressed(BUTTON_RED_PIN)) {
				if (mode_state == 0) {
					clock_mode = 0;
					clk_mode = MODE_NORMAL;
				} else {
					clock_mode = 1;
					setting_pos = CLOCK_HOURS;
					time_t t;
					time(&t);
					localtime_r(&t, &clk_conf);
				}
			}
		}
		break;
		case CLOCK_HOURS: {
			if (blink_state) {
				panel_text[0] = ' ';
				panel_text[1] = ' ';
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) clk_conf.tm_hour -= 1;
			if (is_button_pressed(BUTTON_BLACK_PIN)) clk_conf.tm_hour += 1;
			if (clk_conf.tm_hour < 0) clk_conf.tm_hour = 23;
			else if (clk_conf.tm_hour > 23) clk_conf.tm_hour = 0;
			if (is_button_pressed(BUTTON_RED_PIN)) setting_pos = CLOCK_MINUTES;
		}
		break;
		case CLOCK_MINUTES: {
			if (blink_state) {
				panel_text[2] = ' ';
				panel_text[3] = ' ';
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) clk_conf.tm_min -= 1;
			if (is_button_pressed(BUTTON_BLACK_PIN)) clk_conf.tm_min += 1;
			if (clk_conf.tm_min < 0) clk_conf.tm_min = 23;
			else if (clk_conf.tm_min > 59) clk_conf.tm_min = 0;
			if (is_button_pressed(BUTTON_RED_PIN)) setting_pos = CLOCK_YEAR;
		}
		break;
		case CLOCK_YEAR: {
			if (blink_state) {
				tube_text[6] = ' ';
				tube_text[7] = ' ';
				tube_text[8] = ' ';
				tube_text[9] = ' ';
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) clk_conf.tm_year -= 1;
			if (is_button_pressed(BUTTON_BLACK_PIN)) clk_conf.tm_year += 1;
			if (clk_conf.tm_year < 100) clk_conf.tm_year = 199;
			else if (clk_conf.tm_year > 199) clk_conf.tm_year = 100;
			if (is_button_pressed(BUTTON_RED_PIN)) setting_pos = CLOCK_MONTH;
		}
		break;
		case CLOCK_MONTH: {
			if (blink_state) {
				tube_text[3] = ' ';
				tube_text[4] = ' ';
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) clk_conf.tm_mon -= 1;
			if (is_button_pressed(BUTTON_BLACK_PIN)) clk_conf.tm_mon += 1;
			if (clk_conf.tm_mon < 0) clk_conf.tm_mon = 11;
			else if (clk_conf.tm_mon > 11) clk_conf.tm_mon = 0;
			if (is_button_pressed(BUTTON_RED_PIN)) setting_pos = CLOCK_DAY;
		}
		break;
		case CLOCK_DAY: {
			if (blink_state) {
				tube_text[0] = ' ';
				tube_text[1] = ' ';
			}
			if (is_button_pressed(BUTTON_YELLOW_PIN)) clk_conf.tm_mday -= 1;
			if (is_button_pressed(BUTTON_BLACK_PIN)) clk_conf.tm_mday += 1;
			fix_day(&clk_conf);
			if (is_button_pressed(BUTTON_RED_PIN)) {
				setting_pos = CLOCK_MODE;
				clk_mode = MODE_NORMAL;
				struct timeval tv = { mktime(&clk_conf), 0 };
				settimeofday(&tv, NULL);
				ds1302_set_time(&device, &clk_conf, 0);
				save_clock_settings();
			}
		}
		break;
		default:
		assert(0);
	}
	xSemaphoreTake(display_mutex, portMAX_DELAY);
	display_tube_set_mnemonic(&display.tube, clk_mode,
			DISPLAY_TUBE_MNEMONIC_MINUS);
	display_panel_set_text(&display.panel, panel_text);
	display_tube_set_text(&display.tube, tube_text);
	xSemaphoreGive(display_mutex);
	blink_state = !blink_state;
	return clk_mode;
}

clk_mode_t process_wifi_settings() {
	static wifi_config_t wifi_config = {
		.sta = {
			.ssid = "",
			.password = "",
			.scan_method = EXAMPLE_WIFI_SCAN_METHOD,
			.sort_method = EXAMPLE_WIFI_CONNECT_AP_SORT_METHOD,
			.threshold.rssi = CONFIG_EXAMPLE_WIFI_SCAN_RSSI_THRESHOLD,
			.threshold.authmode = EXAMPLE_WIFI_SCAN_AUTH_MODE_THRESHOLD,
		},
	};
	clk_mode_t clk_mode = MODE_WIFI_SET;
	static enum {
		WIFI_SSID,
		WIFI_PWD
	} settings_pos = WIFI_SSID;
	static size_t ssid_size = 0;
	static size_t password_size = 0;
	static uint8_t symbol = 0;

	if (ssid_size >= sizeof(wifi_config.sta.ssid) ||
	    password_size >= sizeof(wifi_config.sta.password)) {
		ESP_LOGE("process_wifi_settings", "Too long wifi credentials");
		wifi_config.sta.ssid[0] = '\0';
		wifi_config.sta.password[0] = '\0';
		ssid_size = 0;
		password_size = 0;
		xSemaphoreTake(display_mutex, portMAX_DELAY);
		display_tube_set_mnemonic(&display.tube, 0,
			DISPLAY_TUBE_MNEMONIC_MINUS);
		xSemaphoreGive(display_mutex);
		return MODE_NORMAL;
	}

	display_panel_text_t panel_text;
	display_tube_text_t tube_text;
	if (is_button_pressed(BUTTON_YELLOW_PIN)) symbol -= 1;
	if (is_button_pressed(BUTTON_BLACK_PIN)) symbol += 1;
	if (settings_pos == WIFI_SSID) {
		strncpy(panel_text, "SSID", sizeof(panel_text));
		if (symbol) {
			snprintf(tube_text, sizeof(tube_text), "%03i %c %02u",
					symbol, symbol, ssid_size);
		} else {
			snprintf(tube_text, sizeof(tube_text), "nULL  %02u",
					ssid_size);
		}
		if (is_button_pressed(BUTTON_RED_PIN)) {
			wifi_config.sta.ssid[ssid_size++] = symbol;
			if (!symbol) settings_pos = WIFI_PWD;
		}
	} else if (settings_pos == WIFI_PWD) {
		strncpy(panel_text, "PASS", sizeof(panel_text));
		if (symbol) {
			snprintf(tube_text, sizeof(tube_text), "%03i %c %02u",
					symbol, symbol, password_size);
		} else {
			snprintf(tube_text, sizeof(tube_text), "nULL  %02u",
					password_size);
		}
		if (is_button_pressed(BUTTON_RED_PIN)) {
			wifi_config.sta.password[password_size++] = symbol;
			if (!symbol) {
				settings_pos = WIFI_SSID;
				clk_mode = MODE_NORMAL;
				if (wifi_config.sta.ssid[0] != '\0') {
					wifi_sta_do_disconnect();
					ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
					wifi_sta_do_connect(false);
				}
				ssid_size = 0;
				password_size = 0;
				wifi_config.sta.ssid[0] = '\0';
				wifi_config.sta.password[0] = '\0';
			}
		}
	} else {
		assert(0);
	}
	xSemaphoreTake(display_mutex, portMAX_DELAY);
	display_tube_set_mnemonic(&display.tube, clk_mode,
			DISPLAY_TUBE_MNEMONIC_MINUS);
	display_panel_set_mnemonic(&display.panel, 0,
			DISPLAY_PANEL_MNEMONIC_UDOT | DISPLAY_PANEL_MNEMONIC_LDOT);
	display_panel_set_text(&display.panel, panel_text);
	display_tube_set_text(&display.tube, tube_text);
	xSemaphoreGive(display_mutex);
	return clk_mode;
}

int64_t intr_time = 0;
bool interrupt_flag = false;

void button_handler(void *) {
	interrupt_flag = true;
	intr_time = esp_timer_get_time();
	gpio_intr_disable(BUTTON_BLACK_PIN);
}

//		snprintf(tube_text, sizeof(tube_text), "%02lli.%02lli.%04lli\n",
//				(dt/60000000)%100, (dt/1000000)%60, (dt%1000000)/100);

clk_mode_t process_seconds() {
	clk_mode_t clk_mode = MODE_SECS;
	display_panel_text_t panel_text = "SECS";
	display_tube_text_t tube_text;
	static enum {
		SECONDS_STOP_EXIT,
		SECONDS_RUN,
		SECONDS_STOP,
	} process_state = SECONDS_STOP_EXIT;
	static int64_t time_begin = 0;
	static int64_t time_end = 0;
	static bool interrupt_disabled = false;

	if (process_state == SECONDS_STOP_EXIT) {
		interrupt_flag = false;
		interrupt_disabled = false;
		gpio_intr_enable(BUTTON_BLACK_PIN);
		process_state = SECONDS_STOP;
		return MODE_SECS; // No display
	} else if (process_state == SECONDS_RUN) {
		int64_t dt = esp_timer_get_time() - time_begin;
		snprintf(tube_text, sizeof(tube_text), "%02lli.%02lli.%04lli",
				(dt/60000000)%100, (dt/1000000)%60, (dt%1000000)/100);
		if (interrupt_flag) {
			process_state = SECONDS_STOP;
			time_end = intr_time;
			interrupt_flag = false;
			interrupt_disabled = true;
		} else if (is_button_pressed(BUTTON_YELLOW_PIN)) {
			clk_mode = MODE_TIMER;
			intr_time = esp_timer_get_time();
			interrupt_disabled = true;
			gpio_intr_disable(BUTTON_BLACK_PIN);
		}
	} else if (process_state == SECONDS_STOP) {
		int64_t dt = time_end-time_begin;
		snprintf(tube_text, sizeof(tube_text), "%02lli.%02lli.%04lli",
				(dt/60000000)%100, (dt/1000000)%60, (dt%1000000)/100);
		if (interrupt_flag) {
			process_state = SECONDS_RUN;
			time_begin = intr_time - dt;
			interrupt_flag = false;
			interrupt_disabled = true;
		} else if (is_button_pressed(BUTTON_YELLOW_PIN)) {
			gpio_intr_disable(BUTTON_BLACK_PIN);
			process_state = SECONDS_STOP_EXIT;
			clk_mode = MODE_TIMER;
		} else if (is_button_pressed(BUTTON_RED_PIN)) {
			time_begin = time_end;
		}
	} else {
		assert(0);
	}

	if (interrupt_disabled && esp_timer_get_time()-intr_time > 1000000) {
		interrupt_disabled = false;
		gpio_intr_enable(BUTTON_BLACK_PIN);
	}

	xSemaphoreTake(display_mutex, portMAX_DELAY);
	display_tube_set_mnemonic(&display.tube, process_state == SECONDS_RUN,
			DISPLAY_TUBE_MNEMONIC_CIRCLE);
	display_panel_set_mnemonic(&display.panel, 0,
			DISPLAY_PANEL_MNEMONIC_UDOT | DISPLAY_PANEL_MNEMONIC_LDOT);
	display_panel_set_text(&display.panel, panel_text);
	display_tube_set_text(&display.tube, tube_text);
	xSemaphoreGive(display_mutex);
	return clk_mode;
}

void change_clock_mode() {
	if (clock_mode == 0) {
		last_clock_mode = 0;
		ESP_LOGI("time_update", "running SNTP init");
		esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
		config.sync_cb = time_sync_callback;
		esp_netif_sntp_init(&config);
	} else {
		ESP_LOGI("time_update", "running SNTP deinit");
		esp_netif_sntp_deinit();
		last_clock_mode = 1;
	}
}

void alarm_start_process(struct tm *ts) {
	if (xSemaphoreTake(alarm_mutex, portMAX_DELAY) != pdTRUE) return;
	if (ts->tm_min == alarm_min && ts->tm_hour == alarm_hour) {
		if (!alarm_stopped) {
			ESP_LOGI("clock_process", "alarm start");
			alarm_ring_state = RING_ALARM;
		}
	} else {
		alarm_stopped = false;
		if (timer_stop > 0 && esp_timer_get_time() > timer_stop) {
			if (!timer_stopped) {
				ESP_LOGI("clock_process", "timer alarm start");
				alarm_ring_state = RING_TIMER;
			}
		}
	}
	if (alarm_ring_state == RING_ALARM) {
		if (gpio_get_level(BUTTON_RED_PIN)) {
			ESP_LOGI("clock_process", "alarm stop");
			alarm_ring_state = RING_NONE;
			alarm_stopped = true;
		}
		xSemaphoreTake(display_mutex, portMAX_DELAY);
		display_panel_set_text(&display.panel, "CCCP");
		display_tube_set_text(&display.tube, "CEnSOrEd\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0");
		xSemaphoreGive(display_mutex);
		xSemaphoreGive(alarm_mutex);
		vTaskDelay(100);
		return;
	} else if (alarm_ring_state == RING_TIMER) {
		if (gpio_get_level(BUTTON_RED_PIN)) {
			ESP_LOGI("clock_process", "timer alarm stop");
			alarm_ring_state = RING_NONE;
			timer_stopped = true;
		}
		xSemaphoreTake(display_mutex, portMAX_DELAY);
		display_panel_set_text(&display.panel, "bELL");
		display_tube_set_text(&display.tube, "HEHEHEHE\0\0\0\0\0\0\0\0");
		if (timer_stopped) {
			display_panel_set_mnemonic(&display.panel, 0,
					DISPLAY_PANEL_MNEMONIC_BELL);
		}
		xSemaphoreGive(display_mutex);
		xSemaphoreGive(alarm_mutex);
		vTaskDelay(100);
		return;
	}
	xSemaphoreGive(alarm_mutex);
}

clk_mode_t process_timer() {
	static enum {
		TIMER_STOP,
		TIMER_PAUSE,
		TIMER_HOURS,
		TIMER_MINUTES,
		TIMER_RUN
	} process_state = TIMER_STOP;
	clk_mode_t clk_mode = MODE_TIMER;
	static int64_t temp_timer_hours = 0;
	static int64_t temp_timer_minutes = 0;
	display_panel_text_t panel_text;
	display_tube_text_t tube_text = "  bELL  ";
	snprintf(tube_text, 17, "  bELL  ");
	bool bell_display = false;
	static bool blink_state = false;
	static int64_t pause_dt = 0;

	if (timer_stopped) {
		timer_stopped = false;
		process_state = TIMER_STOP;
		timer_stop = -1;
	}
	if (process_state == TIMER_STOP) {
		bell_display = false;
		temp_timer_hours = 0;
		temp_timer_minutes = 0;
		snprintf(panel_text, 5, "%02lli%02lli", temp_timer_hours, temp_timer_minutes);
		if (is_button_pressed(BUTTON_YELLOW_PIN)) {
			clk_mode = MODE_NORMAL;
		} else if (is_button_pressed(BUTTON_RED_PIN)) {
			process_state = TIMER_HOURS;
		}
	} else if (process_state == TIMER_HOURS) {
		bell_display = true;
		if (is_button_pressed(BUTTON_YELLOW_PIN)) temp_timer_hours -= 1;
		if (is_button_pressed(BUTTON_BLACK_PIN)) temp_timer_hours += 1;
		if (temp_timer_hours < 0) temp_timer_hours = 99;
		else if (temp_timer_hours > 99) temp_timer_hours = 0;
		if (is_button_pressed(BUTTON_RED_PIN)) process_state = TIMER_MINUTES;

		snprintf(panel_text, 5, "%02lli%02lli", temp_timer_hours, temp_timer_minutes);
		if (blink_state) {
			panel_text[0] = ' ';
			panel_text[1] = ' ';
		}
	} else if (process_state == TIMER_MINUTES) {
		bell_display = true;
		if (is_button_pressed(BUTTON_YELLOW_PIN)) temp_timer_minutes -= 1;
		if (is_button_pressed(BUTTON_BLACK_PIN)) temp_timer_minutes += 1;
		if (temp_timer_minutes < 0) temp_timer_minutes = 59;
		else if (temp_timer_minutes > 59) temp_timer_minutes = 0;
		if (is_button_pressed(BUTTON_RED_PIN)) {
			timer_stop = esp_timer_get_time() + 
				(60000000)*(temp_timer_minutes+temp_timer_hours*60);
			process_state = TIMER_RUN;
		}

		snprintf(panel_text, 5, "%02lli%02lli", temp_timer_hours, temp_timer_minutes);
		if (blink_state) {
			panel_text[2] = ' ';
			panel_text[3] = ' ';
		}
	} else if (process_state == TIMER_RUN) {
		bell_display = true;
		int64_t dt = timer_stop - esp_timer_get_time();
		if (dt < 0) dt = 0;
		snprintf(panel_text, sizeof(panel_text), "%02lli%02lli",
				(dt/3600000000LL)%100, (dt/60000000LL)%60);
		if (is_button_pressed(BUTTON_YELLOW_PIN)) {
			clk_mode = MODE_NORMAL;
		} else if (is_button_pressed(BUTTON_BLACK_PIN)) {
			process_state = TIMER_PAUSE;
			pause_dt = dt;
			timer_stop = -timer_stop;
		}
	} else if (process_state == TIMER_PAUSE) {
		bell_display = false;
		snprintf(panel_text, sizeof(panel_text), "%02lli%02lli",
				(pause_dt/3600000000LL)%100, (pause_dt/60000000LL)%60);
		if (is_button_pressed(BUTTON_BLACK_PIN) && 
				timer_stop+esp_timer_get_time()+pause_dt > 1000000) {
			timer_stop = esp_timer_get_time()+pause_dt;
			process_state = TIMER_RUN;
		} else if (is_button_pressed(BUTTON_YELLOW_PIN)) {
			clk_mode = MODE_NORMAL;
		} else if (is_button_pressed(BUTTON_RED_PIN)) {
			process_state = TIMER_STOP;
			timer_stop = -1;
		}
	} else {
		assert(0);
	}
	xSemaphoreTake(display_mutex, portMAX_DELAY);
	display_panel_set_mnemonic(&display.panel, bell_display,
			DISPLAY_PANEL_MNEMONIC_BELL);
	display_panel_set_mnemonic(&display.panel, 1,
			DISPLAY_PANEL_MNEMONIC_UDOT | DISPLAY_PANEL_MNEMONIC_LDOT);
	display_panel_set_text(&display.panel, panel_text);
	display_tube_set_text(&display.tube, tube_text);
	xSemaphoreGive(display_mutex);
	blink_state = !blink_state;
	return clk_mode;
}

void clock_process(void *) {
	clk_mode_t clk_mode = MODE_NORMAL;
	while (1) {
		if (last_clock_mode != clock_mode) change_clock_mode();
		time_t current_time = time(NULL);
		struct tm *ts = localtime(&current_time);

		alarm_start_process(ts);
		if (alarm_ring_state != RING_NONE) continue;
		if (clk_mode == MODE_NORMAL) {
			display_time(ts);
			vTaskDelay(pdMS_TO_TICKS(1000));
		} else if (clk_mode == MODE_SETTINGS_SEL) {
			clk_mode = process_settings_select();
			vTaskDelay(pdMS_TO_TICKS(100));
		} else if (clk_mode == MODE_ALARM_SET) {
			clk_mode = process_alarm_settings();
			vTaskDelay(pdMS_TO_TICKS(100));
		} else if (clk_mode == MODE_TIME_SET) {
			clk_mode = process_clock_settings();
			vTaskDelay(pdMS_TO_TICKS(100));
		} else if (clk_mode == MODE_WIFI_SET) {
			clk_mode = process_wifi_settings();
			vTaskDelay(pdMS_TO_TICKS(100));
		} else if (clk_mode == MODE_SECS) {
			clk_mode = process_seconds();
			vTaskDelay(pdMS_TO_TICKS(50));
		} else if (clk_mode == MODE_TIMER) {
			clk_mode = process_timer();
			vTaskDelay(pdMS_TO_TICKS(100));
		} else {
			assert(0);
		}

		if (clk_mode == MODE_NORMAL) {
			if (is_button_pressed(BUTTON_BLACK_PIN)) {
				clk_mode = MODE_SETTINGS_SEL;
			} else if (is_button_pressed(BUTTON_YELLOW_PIN)) {
				clk_mode = MODE_SECS;
			}
		}
	}
}

void time_update(void *) {
	ESP_ERROR_CHECK( nvs_flash_init() );
	ESP_ERROR_CHECK( esp_netif_init() );
	ESP_ERROR_CHECK( esp_event_loop_create_default() );
	wifi_connect(default_ssid, default_password);

	if (clock_mode == 0) {
		ESP_LOGI("time_update", "running SNTP init");
		esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
		config.sync_cb = time_sync_callback;
		esp_netif_sntp_init(&config);
	}

	//example_disconnect();
	while(1)
		vTaskDelay(pdMS_TO_TICKS(1000*60*60));
}

const uint16_t music_alarm[416] = {
	392, 392, 392, 392,
	523, 523, 523, 523, 523, 523, 523, 523, 392, 392, 392, 440, 494, 494, 494, 494,
	330, 330, 330, 330, 330, 330, 330, 330, 440, 440, 440, 440, 440, 440, 440, 440,
	392, 392, 392, 349, 392, 392, 392, 392, 262, 262, 262, 262, 262, 262, 262, 262,
	294, 294, 294, 294, 294, 294, 294, 294, 294, 294, 294, 330, 349, 349, 349, 349,
	349, 349, 349, 392, 440, 440, 440, 440, 494, 494, 523, 523, 587, 587, 587, 587,
	587, 587, 587, 587, 587, 587, 587, 587, 392, 392, 392, 392, 659, 659, 659, 659,
	659, 659, 659, 659, 587, 587, 587, 523, 587, 587, 587, 587, 494, 494, 494, 494,
	392, 392, 392, 392, 392, 392, 392, 392, 392, 392, 392, 392, 523, 523, 523, 523,
	523, 523, 523, 523, 494, 494, 494, 440, 494, 494, 494, 494, 330, 330, 330, 330,
	330, 330, 330, 330, 330, 330, 330, 330, 440, 440, 440, 440, 392, 392, 392, 392,
	392, 392, 392, 392, 349, 349, 349, 330, 349, 349, 349, 349, 294, 294, 294, 294,
	494, 494, 494, 494, 494, 494, 440, 440, 392, 392, 392, 392, 440, 440, 440, 440,
	494, 494, 494, 494, 494, 494, 494, 494, 392, 392, 392, 392, 392, 392, 392, 392,
	523, 523, 523, 523, 523, 523, 494, 494, 440, 440, 440, 440, 494, 494, 494, 494,
	523, 523, 523, 523, 523, 523, 523, 523, 523, 523, 523, 523, 587, 587, 587, 587,
	659, 659, 659, 659, 659, 659, 587, 587, 523, 523, 523, 523, 587, 587, 587, 587,
	659, 659, 659, 659, 659, 659, 659, 659, 523, 523, 523, 523, 587, 587, 587, 587,
	659, 659, 659, 659, 659, 659, 587, 587, 523, 523, 523, 523, 494, 494, 494, 494,
	523, 523, 523, 523, 523, 523, 523, 523, 440, 440, 440, 440, 494, 494, 494, 494,
	523, 523, 523, 523, 523, 523, 494, 494, 440, 440, 440, 440, 494, 494, 494, 494,
	523, 523, 523, 523, 523, 523, 523, 523, 440, 440, 440, 440, 440, 440, 440, 440,
	587, 587, 587, 587, 587, 587, 523, 523, 494, 494, 494, 494, 440, 440, 440, 440,
	392, 392, 392, 392, 392, 392, 392, 392, 262, 262, 262, 262, 523, 523, 523, 523,
	523, 523, 523, 523, 523, 523, 523, 523, 523, 523, 523, 523,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0
};

const uint16_t music_timer[] = {
    // --- Такт 1: Разгон на Bb4 ---
    466, 466, 466, 466, // Bb4 x4
    466, 466, 466, 466, // Bb4 x4
    466, 466, 466, 466, // Bb4 x4
    587, 587, 587, 587, // D5 x4

    // --- Такт 2: Подъём C5 -> F5 -> G5 ---
    523, 523, 523, 523, // C5 x4
    698, 698, 698, 698, // F5 x4
    784, 784, 784, 784, // G5 x4
    784, 784, 784, 784, // G5 x4

    // --- Такт 3: Спуск к основному риффу ---
    784, 784, 784, 784, // G5 x4
    523, 466, 440, 349, // C5, Bb4, A4, F4 (быстрая сбивка)
    392, 0,   392, 587, // G4 (8-я), G4 (16-я), D5 (16-я)
    523, 523, 466, 466, // C5 (тянется 8-ю), Bb4 (тянется 8-ю)

    // --- Такт 4: Вторая фраза риффа и высокая трель ---
    440, 0,   440, 440, // A4 (8-я), A4 (16-я), A4 (16-я)
    523, 523, 466, 440, // C5 (тянется 8-ю), Bb4 (16-я), A4 (16-я)
    392, 0,   392, 932, // G4 (8-я), G4 (16-я), Bb5 (16-я)
    880, 932, 880, 932, // A5, Bb5, A5, Bb5 (четыре 16-х)

    // --- Такт 5: Повтор основного риффа ---
    392, 0,   392, 932, // G4 (8-я), G4 (16-я), Bb5 (16-я)
    880, 932, 880, 932, // A5, Bb5, A5, Bb5
    392, 0,   392, 587, // G4, G4, D5
    523, 523, 466, 466, // C5 (8-я), Bb4 (8-я)

    // --- Такт 6: Переход на октаву выше ---
    440, 0,   440, 440, // A4, A4, A4
    523, 523, 466, 440, // C5 (8-я), Bb4, A4
    392, 0,   392, 932, // G4, G4, Bb5
    880, 932, 880, 932, // A5, Bb5, A5, Bb5

    // --- Такт 7: Кульминация дропа (верхняя октава) ---
    784, 0,   784, 1175,// G5, G5, D6
    1047,1047,932, 932, // C6 (8-я), Bb5 (8-я)
    880, 0,   880, 880, // A5, A5, A5
    1047,1047,932, 880, // C6 (8-я), Bb5, A5

    // --- Такт 8: Финал квадрата ---
    784, 0,   784, 1865,// G5, G5, Bb6
    1760,1865,1760,1865,// A6, Bb6, A6, Bb6
    784, 0,   784, 1865,// G5, G5, Bb6
    1760,1865,1760,1865, // A6, Bb6, A6, Bb6
						//     // --- Такт 9: Основной рифф в высокой октаве ---
    784, 0,   784, 1175, // G5, -, G5, D6
    1047,1047,932, 932,  // C6 (8-я), Bb5 (8-я)
    880, 0,   880, 880,  // A5, -, A5, A5
    1047,1047,932, 880,  // C6 (8-я), Bb5, A5

    // --- Такт 10: Высокая трель ---
    784, 0,   784, 1865, // G5, -, G5, Bb6
    1760,1865,1760,1865, // A6, Bb6, A6, Bb6
    784, 0,   784, 1865, // G5, -, G5, Bb6
    1760,1865,1760,1865, // A6, Bb6, A6, Bb6

    // --- Такт 11: Повтор высокой фразы ---
    784, 0,   784, 1175, // G5, -, G5, D6
    1047,1047,932, 932,  // C6 (8-я), Bb5 (8-я)
    880, 0,   880, 880,  // A5, -, A5, A5
    1047,1047,932, 880,  // C6 (8-я), Bb5, A5

    // --- Такт 12: Вторая высокая трель ---
    784, 0,   784, 1865, // G5, -, G5, Bb6
    1760,1865,1760,1865, // A6, Bb6, A6, Bb6
    784, 0,   784, 1865, // G5, -, G5, Bb6
    1760,1865,1760,1865, // A6, Bb6, A6, Bb6

    // --- Такт 13: Бридж / вариация с подъёмом ---
    784, 0,   784, 1175, // G5, -, G5, D6
    1047,1047,932, 932,  // C6, Bb5
    880, 0,   880, 1175, // A5, -, A5, D6
    1047,1047,932, 880,  // C6, Bb5, A5

    // --- Такт 14: Нагнетание перед сбивкой ---
    784, 0,   784, 1568, // G5, -, G5, G6
    1397,1397,1175,1175, // F6 (8-я), D6 (8-я)
    1047,1047,932, 932,  // C6 (8-я), Bb5 (8-я)
    880, 880, 698, 698,  // A5 (8-я), F5 (8-я)

    // --- Такт 15: Финальная фраза квадрата ---
    784, 0,   784, 1175, // G5, -, G5, D6
    1047,1047,932, 932,  // C6, Bb5
    880, 0,   880, 880,  // A5, -, A5, A5
    1047,1047,932, 880,  // C6, Bb5, A5

    // --- Такт 16: Финальный филл (возврат на 1-й такт) ---
    784, 0,   784, 1865, // G5, -, G5, Bb6
    1760,1865,1760,1865, // A6, Bb6, A6, Bb6
    1568,1397,1175,1047, // G6, F6, D6, C6 (быстрый каскад вниз)
    932, 880, 698, 587   // Bb5, A5, F5, D5 (выход на Bb4 первого такта)
};

void alarm_process(void *) {
	gpio_set_direction(15, GPIO_MODE_OUTPUT);
	ledc_channel_config(&(ledc_channel_config_t)
			{
			.gpio_num = ALARM_PIN,
			.speed_mode = LEDC_HIGH_SPEED_MODE,
			.channel = LEDC_CHANNEL_1,
			.timer_sel = LEDC_TIMER_1,
			.duty = 0
			});
	//ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, 0);
	ledc_timer_config(&(const ledc_timer_config_t)
		{
		.speed_mode = LEDC_HIGH_SPEED_MODE,
		.duty_resolution = LEDC_TIMER_16_BIT,
		.timer_num = LEDC_TIMER_1,
		.freq_hz = music_alarm[0],
		.clk_cfg = RMT_CLK_SRC_APB
		});
	static size_t alarm_pos = 0;
	ESP_LOGI("alarm_process", "alarm process run");
	while (1) {
		int delay1 = 0;
		int delay2 = 0;
		const uint16_t *ptr;
		if (xSemaphoreTake(alarm_mutex, portMAX_DELAY) != pdTRUE) continue;
		if (alarm_ring_state == RING_NONE) {
			if (alarm_pos != 0) {
				ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, 0);
				ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);
				ESP_LOGI("alarm_process", "alarm stop");
				alarm_pos = 0;
			}
		} else {
			ptr = (alarm_ring_state == RING_ALARM) ? music_alarm : music_timer;
			const size_t size =
				(alarm_ring_state == RING_ALARM) ? 
					sizeof(music_alarm)/sizeof(uint16_t) : 
					sizeof(music_timer)/sizeof(uint16_t);
			delay1 = (alarm_ring_state == RING_ALARM) ? 197 : 110;
			delay2 = (alarm_ring_state == RING_ALARM) ? 0 : 25;
			if (alarm_pos == 0) {
				ESP_LOGI("alarm_process", "alarm start");
				ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, 32000);
				ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);
				ledc_set_freq(LEDC_HIGH_SPEED_MODE, LEDC_TIMER_1, ptr[alarm_pos++]);
			} else if (alarm_pos >= size) {
				alarm_pos = 0;
			} else if (ptr[alarm_pos] != 0) {
				ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, 32000);
				ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);
				ledc_set_freq(LEDC_HIGH_SPEED_MODE, LEDC_TIMER_1, ptr[alarm_pos++]);
			} else {
				ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, 0);
				ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);
				alarm_pos++;
			}
		}
		xSemaphoreGive(alarm_mutex);
		if (alarm_pos == 0) {
			vTaskDelay(pdMS_TO_TICKS(1000));
		} else {
			if (delay2 == 0) {
				if (ptr[alarm_pos] != ptr[alarm_pos-1]) {
					vTaskDelay(pdMS_TO_TICKS(delay1-20));
					ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, 0);
					ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);
					vTaskDelay(pdMS_TO_TICKS(20));
				} else {
					vTaskDelay(pdMS_TO_TICKS(delay1));
				}
			} else {
				vTaskDelay(pdMS_TO_TICKS(delay1));
				ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, 0);
				ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);
				vTaskDelay(pdMS_TO_TICKS(delay2));
			}
		}
	}
}

void app_main(void) {
	gpio_config_t button_conf = {
		.pin_bit_mask = (1ULL << BUTTON_BLACK_PIN) |
		                (1ULL << BUTTON_RED_PIN)  |
		                (1ULL << BUTTON_YELLOW_PIN),
		.mode = GPIO_MODE_INPUT,
		.pull_up_en = GPIO_PULLUP_ENABLE,
		.pull_down_en = GPIO_PULLDOWN_DISABLE,
		.intr_type = GPIO_INTR_DISABLE
	};
	gpio_config(&button_conf);
	gpio_isr_register(button_handler, NULL, 0, NULL);
	gpio_set_intr_type(BUTTON_BLACK_PIN, GPIO_INTR_POSEDGE);

	ds1302_init(&device, DS_CLK, DS_IO, DS_RST);
	ds1302_write_byte(&device, 0, REGION_CLOCK, REG_CONTROL);
	load_clock_settings();
    setenv("TZ", "MSK-3", 1);
	tzset();
	struct tm ts = {};
	ds1302_get_time(&device, &ts);
	struct timeval tv = { mktime(&ts), 0 };
	settimeofday(&tv, NULL);
	display_mutex = xSemaphoreCreateMutex();
	if (!display_mutex) {
		ESP_LOGE("main", "Failed to create mutex");
		return;
	}
	alarm_mutex = xSemaphoreCreateMutex();
	if (!alarm_mutex) {
		ESP_LOGE("main", "Failed to create mutex");
		return;
	}

	display = display_init((display_pinout_t){ .latch = 14, .clock = 12, .data = 27, .pwm = 13 });

	ESP_LOGI("main", "alarm_process run");
	xTaskCreate(alarm_process, "alarm_process", 4096, NULL, 5, NULL);
	ESP_LOGI("main", "clock_process run");
	xTaskCreate(clock_process, "clock_process", 4096, NULL, 6, NULL);
	ESP_LOGI("main", "time_update_run");
	xTaskCreate(time_update, "time_update", 4096, NULL, 7, NULL);
	ESP_LOGI("main", "display_process run");
	xTaskCreatePinnedToCore(display_process, "display_process", 4096, NULL, 5, NULL, 1);
}
