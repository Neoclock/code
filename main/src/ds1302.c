#include <assert.h>

#include "driver/gpio.h"
#include "esp_log.h"

#include "ds1302.h"


void ds1302_init(ds1302_t *device, int gpio_clk, int gpio_io, int gpio_rst) {
	device->gpio_clk = gpio_clk;
	device->gpio_io = gpio_io;
	device->gpio_rst = gpio_rst;
	gpio_set_direction(gpio_clk, GPIO_MODE_OUTPUT);
	gpio_set_direction(gpio_io, GPIO_MODE_OUTPUT);
	gpio_set_direction(gpio_rst, GPIO_MODE_OUTPUT);
	gpio_set_level(gpio_clk, 0);
	gpio_set_level(gpio_io, 0);
	gpio_set_level(gpio_rst, 0);
}

void ds1302_write_byte(ds1302_t *device, uint8_t data, ds1302_region_t region, size_t addr) {
	assert(region == REGION_RAM || region == REGION_CLOCK);
	assert(addr <= 0b11110);
	if (region == REGION_CLOCK) assert(addr <= REG_TRICLE_CHARGER);
	uint8_t cmd = (1 << 7) | (addr << 1) | (region << 6) | 0;
	ESP_LOGI("ds1302", "Write byte: %x cmd: %x", data, cmd);

	gpio_set_level(device->gpio_rst, 1);
	for (size_t i = 0; i < 8; i++) {
		gpio_set_level(device->gpio_io, (cmd >> i) & 1);
		gpio_set_level(device->gpio_clk, 1);
		gpio_set_level(device->gpio_clk, 0);
	}

	for (size_t i = 0; i < 8; i++) {
		gpio_set_level(device->gpio_io, (data >> i) & 1);
		gpio_set_level(device->gpio_clk, 1);
		gpio_set_level(device->gpio_clk, 0);
	}
	gpio_set_level(device->gpio_rst, 0);
}

void ds1302_write_burst(ds1302_t *device, uint8_t *buf, ds1302_region_t region) {
	assert(region == REGION_RAM || region == REGION_CLOCK);
	uint8_t cmd = (1 << 7) | (region << 6) | 0b111110;
	size_t burst_size = region == REGION_CLOCK ? 8 : 31;

	gpio_set_level(device->gpio_rst, 1);
	for (size_t i = 0; i < 8; i++) {
		gpio_set_level(device->gpio_io, (cmd >> i) & 1);
		gpio_set_level(device->gpio_clk, 1);
		gpio_set_level(device->gpio_clk, 0);
	}

	for (size_t j = 0; j < burst_size; j++) {
		for (size_t i = 0; i < 8; i++) {
			gpio_set_level(device->gpio_io, (buf[j] >> i) & 1);
			gpio_set_level(device->gpio_clk, 1);
			gpio_set_level(device->gpio_clk, 0);
		}
	}
	gpio_set_level(device->gpio_rst, 0);
	for (int i = 0; i < burst_size; i++) {
		ESP_LOGI("ds1302_write_burst", "burst[%i]: %x", i, buf[i]);
	}
}

uint8_t ds1302_read_byte(ds1302_t *device, ds1302_region_t region, size_t addr) {
	assert(region == REGION_RAM || region == REGION_CLOCK);
	assert(addr <= 0b11110);
	if (region == REGION_CLOCK) assert(addr <= REG_TRICLE_CHARGER);
	uint8_t cmd = (1 << 7) | (addr << 1) | (region << 6) | 1;

	gpio_set_level(device->gpio_rst, 1);
	for (size_t i = 0; i < 8; i++) {
		gpio_set_level(device->gpio_io, (cmd >> i) & 1);
		gpio_set_level(device->gpio_clk, 1);
		if (i < 7) gpio_set_level(device->gpio_clk, 0);
	}

	uint8_t result = 0;
	gpio_set_direction(device->gpio_io, GPIO_MODE_INPUT);
	for (size_t i = 0; i < 8; i++) {
		gpio_set_level(device->gpio_clk, 0);
		result |= gpio_get_level(device->gpio_io) << i;
		if (i < 7) gpio_set_level(device->gpio_clk, 1);
	}
	gpio_set_level(device->gpio_rst, 0);
	gpio_set_direction(device->gpio_io, GPIO_MODE_OUTPUT);
	gpio_set_level(device->gpio_io, 0);
	ESP_LOGI("ds1302", "Read byte: %x", result);
	return result;
}

void ds1302_read_burst(ds1302_t *device, uint8_t *buf, ds1302_region_t region) {
	assert(region == REGION_RAM || region == REGION_CLOCK);
	uint8_t cmd = (1 << 7) | (region << 6) | 0b111111;
	size_t burst_size = region == REGION_CLOCK ? 8 : 31;

	gpio_set_level(device->gpio_rst, 1);
	for (size_t i = 0; i < 8; i++) {
		gpio_set_level(device->gpio_io, (cmd >> i) & 1);
		gpio_set_level(device->gpio_clk, 1);
		if (i < 7) gpio_set_level(device->gpio_clk, 0);
	}

	gpio_set_direction(device->gpio_io, GPIO_MODE_INPUT);
	for (size_t j = 0; j < burst_size; j++) {
		for (size_t i = 0; i < 8; i++) {
			gpio_set_level(device->gpio_clk, 0);
			buf[j] |= gpio_get_level(device->gpio_io) << i;
			if (j != burst_size-1 || i != 7) gpio_set_level(device->gpio_clk, 1);
		}
	}
	gpio_set_level(device->gpio_rst, 0);
	gpio_set_direction(device->gpio_io, GPIO_MODE_OUTPUT);
	gpio_set_level(device->gpio_io, 0);
	for (int i = 0; i < burst_size; i++) {
		ESP_LOGI("ds1302_read_burst", "burst[%i]: %x", i, buf[i]);
	}
}

int ds1302_get_seconds(ds1302_t *device) {
	uint8_t reg = ds1302_read_byte(device, REGION_CLOCK, REG_SEC);
	int digit1 = reg & 0b1111;
	int digit10 = (reg >> 4) & 0b111;
	return digit10*10+digit1;
}

int ds1302_get_minutes(ds1302_t *device) {
	uint8_t reg = ds1302_read_byte(device, REGION_CLOCK, REG_MIN);
	int digit1 = reg & 0b1111;
	int digit10 = (reg >> 4) & 0b111;
	return digit10*10+digit1;
}

int ds1302_get_hours(ds1302_t *device) {
	uint8_t reg = ds1302_read_byte(device, REGION_CLOCK, REG_HR);
	int digit1 = reg & 0b1111;
	int digit10 = (reg >> 4) & 0b11;
	return digit10*10+digit1;
}

int ds1302_get_day(ds1302_t *device) {
	uint8_t reg = ds1302_read_byte(device, REGION_CLOCK, REG_DATE);
	int digit1 = reg & 0b1111;
	int digit10 = (reg >> 4) & 0b11;
	return digit10*10+digit1;
}

int ds1302_get_month(ds1302_t *device) {
	uint8_t reg = ds1302_read_byte(device, REGION_CLOCK, REG_MONTH);
	int digit1 = reg & 0b1111;
	int digit10 = (reg >> 4) & 0b1;
	return digit10*10+digit1;
}

int ds1302_get_year(ds1302_t *device) {
	uint8_t reg = ds1302_read_byte(device, REGION_CLOCK, REG_MONTH);
	int digit1 = reg & 0b1111;
	int digit10 = (reg >> 4) & 0b1111;
	return digit10*10+digit1+2000;
}

void ds1302_set_write_protect(ds1302_t *device, int state) {
	uint8_t reg = (state && state) << 7;
	ds1302_write_byte(device, reg, REGION_CLOCK, REG_CONTROL);
}

void ds1302_set_seconds(ds1302_t *device, int val, int halt) {
	assert(val <= 59 && val >= 0);
	uint8_t reg = (halt && halt)<<7 | (((val/10) << 4)&0b1110000) | ((val%10)&0b1111);
	ds1302_write_byte(device, reg, REGION_CLOCK, REG_SEC);
}

void ds1302_set_minutes(ds1302_t *device, int val) {
	assert(val <= 59 && val >= 0);
	uint8_t reg = (((val/10) << 4)&0b1110000) | ((val%10)&0b1111);
	ds1302_write_byte(device, reg, REGION_CLOCK, REG_MIN);
}

void ds1302_set_hours(ds1302_t *device, int val) {
	assert(val <= 23 && val >= 0);
	uint8_t reg = (((val/10) << 4)&0b110000) | ((val%10)&0b1111);
	ds1302_write_byte(device, reg, REGION_CLOCK, REG_HR);
}

void ds1302_set_day(ds1302_t *device, int val) {
	assert(val <= 31 && val >= 0);
	uint8_t reg = (((val/10) << 4)&0b110000) | ((val%10)&0b1111);
	ds1302_write_byte(device, reg, REGION_CLOCK, REG_DATE);
}

void ds1302_set_month(ds1302_t *device, int val) {
	assert(val <= 12 && val >= 0);
	uint8_t reg = (((val/10) << 4)&0b10000) | ((val%10)&0b1111);
	ds1302_write_byte(device, reg, REGION_CLOCK, REG_MONTH);
}

void ds1302_set_year(ds1302_t *device, int val) {
	assert(val <= 2099 && val >= 2000);
	val -= 2000;
	uint8_t reg = (((val/10) << 4)&0b11110000) | ((val%10)&0b1111);
	ds1302_write_byte(device, reg, REGION_CLOCK, REG_YEAR);
}

void ds1302_get_time(ds1302_t *device, struct tm *ts) {
	uint8_t regs[8] = {};
	ds1302_read_burst(device, regs, REGION_CLOCK);
	ts->tm_sec  = ((regs[0]>>4)&0b111)*10 + (regs[0]&0b1111);
	ts->tm_min  = ((regs[1]>>4)&0b111)*10 + (regs[1]&0b1111);
	ts->tm_hour = ((regs[2]>>4)& 0b11)*10 + (regs[2]&0b1111);
	ts->tm_mday = ((regs[3]>>4)& 0b11)*10 + (regs[3]&0b1111);
	ts->tm_mon  = ((regs[4]>>4)&  0b1)*10 + (regs[4]&0b1111) - 1;
	ts->tm_wday = (regs[5]&0b111) - 1;
	ts->tm_isdst = 0;
	ts->tm_year = ((regs[6]>>4)&0b1111)*10 + (regs[6]&0b1111) + 100;
}

void ds1302_set_time(ds1302_t *device, const struct tm *ts, int halt) {
	uint8_t regs[8] = {};
	regs[0] = ((ts->tm_sec/10)&0b111)<<4 | ((ts->tm_sec%10)&0b1111) | (halt&&halt)<<7;
	regs[1] = ((ts->tm_min/10)&0b111)<<4 | ((ts->tm_min%10)&0b1111);
	regs[2] = ((ts->tm_hour/10)&0b11)<<4 | ((ts->tm_hour%10)&0b1111);
	regs[3] = ((ts->tm_mday/10)&0b11)<<4 | ((ts->tm_mday%10)&0b1111);
	regs[4] = (((ts->tm_mon+1)/10)&0b11)<<4 | (((ts->tm_mon+1)%10)&0b1111);
	regs[5] = ((ts->tm_wday+1)%10)&0b111;
	regs[6] = (((ts->tm_year%100)/10)&0b1111)<<4 | ((ts->tm_year%10)&0b1111);
	ds1302_write_burst(device, regs, REGION_CLOCK);
}
