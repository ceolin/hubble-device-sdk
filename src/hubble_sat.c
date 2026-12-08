/*
 * Copyright (c) 2024 Hubble Network, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <hubble/hubble.h>
#include <hubble/sat.h>
#include <hubble/port/sys.h>
#include <hubble/port/sat_radio.h>

#ifdef CONFIG_HUBBLE_SAT_NETWORK_DTM_MODE
#include <hubble/sat/dtm.h>
#endif

#include "hubble_priv.h"
#include "utils/macros.h"

/*
 * hubble_sat_packet_send() spreads the transmissions of a mode over this
 * time, in seconds.
 */
#define _SAT_TX_WINDOW_S 160U

/* The expected drift should not exceed 90 min */
#define _SAT_MAX_TIME_DRIFT_MSEC (90U * 60U * 1000U)

const struct hubble_sat_transmission_mode hubble_sat_reliability_normal = {
	.interval_s = 20U,
	.tx_count_max = UINT8_MAX,
};

const struct hubble_sat_transmission_mode hubble_sat_reliability_high = {
	.interval_s = 10U,
	.tx_count_max = UINT8_MAX,
};

uint32_t hubble_internal_time_drift_get(void)
{
	uint64_t elapsed_ms;
	uint64_t drift_ms;

	elapsed_ms = hubble_time_get() - hubble_internal_time_last_synced_get();

	drift_ms =
		(elapsed_ms * CONFIG_HUBBLE_SAT_NETWORK_DEVICE_TDR) / 1000000ULL;

	return (uint32_t)HUBBLE_MIN(_SAT_MAX_TIME_DRIFT_MSEC, drift_ms);
}

/*
 * Time from the start of a transmission to the start of the next one, in
 * microseconds. Without an interval the transmissions are back to back, so it
 * is the over-the-air time of the packet: every symbol takes
 * HUBBLE_WAIT_SYMBOL_OFF_US with the carrier off followed by
 * HUBBLE_WAIT_SYMBOL_US with the carrier on. The time the board takes to
 * change channel between frames is not included.
 */
static uint32_t _tx_period_us_get(const struct hubble_sat_packet *packet,
				  uint8_t interval_s)
{
	if (interval_s == 0U) {
		return (uint32_t)hubble_internal_sat_packet_symbols_count_get(packet) *
		       (HUBBLE_WAIT_SYMBOL_OFF_US + HUBBLE_WAIT_SYMBOL_US);
	}

	return interval_s * HUBBLE_USEC_PER_SEC;
}

static uint16_t _additional_retries_count(uint32_t period_us)
{
	uint16_t ret;
	uint32_t drift_ms;

	drift_ms = hubble_internal_time_drift_get();

	HUBBLE_LOG_DEBUG("Time drift since last sync: %u ms", drift_ms);

	ret = (uint16_t)HUBBLE_MIN(UINT16_MAX,
				   ((uint64_t)drift_ms * HUBBLE_USEC_PER_MSEC) / period_us);

	HUBBLE_LOG_DEBUG("Number of additional retries due TDR: %u", ret);

	return ret;
}

uint32_t hubble_internal_sat_transmission_period_get(void)
{
	const struct hubble_sat_transmission_mode *mode =
		HUBBLE_SAT_RELIABILITY_NORMAL;
	uint32_t tx_count = (_SAT_TX_WINDOW_S / mode->interval_s) +
			    _additional_retries_count(mode->interval_s * HUBBLE_USEC_PER_SEC);

	tx_count = HUBBLE_MIN(mode->tx_count_max, tx_count);

	/* x1000U to return the interval in ms */
	return (tx_count * mode->interval_s) * 1000U;
}

int hubble_internal_sat_init(void)
{
	int ret;

	ret = hubble_sat_port_init();
	if (ret != 0) {
		HUBBLE_LOG_ERROR(
			"Hubble Satellite Network initialization failed");
		return ret;
	}

	hubble_internal_channel_hopping_sequence_set();

	return 0;
}

int hubble_internal_sat_deinit(void)
{
	int ret;

	ret = hubble_sat_port_deinit();
	if (ret != 0) {
		return ret;
	}

	return hubble_sat_satellites_set(NULL, 0);
}

int hubble_sat_packet_send(const struct hubble_sat_packet *packet,
			   const struct hubble_sat_transmission_mode *mode)
{
	int ret;
	uint16_t retries;
	uint8_t interval_s;

	if (packet == NULL) {
		return -EINVAL;
	}

	if (mode == NULL) {
		retries = 1U;
		interval_s = 0U;
	} else {
		uint32_t period_us;
		uint32_t tx_count;

		if (mode->tx_count_max == 0U) {
			return -EINVAL;
		}

		interval_s = mode->interval_s;
		period_us = _tx_period_us_get(packet, interval_s);
		tx_count = HUBBLE_MAX(
			1U, (_SAT_TX_WINDOW_S * HUBBLE_USEC_PER_SEC) / period_us);
		tx_count += _additional_retries_count(period_us);

		retries = (uint16_t)HUBBLE_MIN(mode->tx_count_max, tx_count);
	}

	HUBBLE_LOG_DEBUG("Number of retries: %u - interval: %u seconds",
			 retries, interval_s);

	ret = hubble_sat_port_packet_send(packet, retries, interval_s);
	if (ret < 0) {
		HUBBLE_LOG_WARNING(
			"Hubble Satellite packet transmission failed");
		return ret;
	}

	HUBBLE_LOG_INFO("Hubble Satellite packet sent");

	return 0;
}

int hubble_sat_packet_pass_send(const struct hubble_sat_packet *packet,
				const struct hubble_sat_transmission_mode *mode,
				const struct hubble_sat_pass_info *pass)
{
	int ret;
	uint16_t retries;
	uint8_t interval_s;

	/* A single transmission (no mode) does not cover a pass */
	if (packet == NULL || pass == NULL || mode == NULL) {
		return -EINVAL;
	}

	if (mode->tx_count_max == 0U) {
		return -EINVAL;
	}

	interval_s = mode->interval_s;
	retries = (uint16_t)HUBBLE_MIN(
		mode->tx_count_max,
		HUBBLE_MAX(1U, ((uint64_t)pass->duration * HUBBLE_USEC_PER_MSEC) /
				       _tx_period_us_get(packet, interval_s)));

	HUBBLE_LOG_DEBUG("Number of retries: %u - interval: %u seconds",
			 retries, interval_s);

	ret = hubble_sat_port_packet_send(packet, retries, interval_s);
	if (ret < 0) {
		HUBBLE_LOG_WARNING(
			"Hubble Satellite packet transmission failed");
		return ret;
	}

	HUBBLE_LOG_INFO("Hubble Satellite packet sent");

	return 0;
}

#ifdef CONFIG_HUBBLE_SAT_NETWORK_DTM_MODE

int hubble_sat_dtm_packet_send(enum hubble_sat_dtm_packet_type type,
			       int8_t channel)
{
	struct hubble_sat_packet packet;
	/* Hold max possible user data */
	char buffer[13];
	uint8_t len;
	int ret;

	if (type == HUBBLE_SAT_DTM_PACKET_SINGLE_FRAME) {
		packet.length = HUBBLE_SAT_DTM_PACKET_ONE_FRAME_ONLY_LEN;
		goto end;
	}
	switch (type) {
	case HUBBLE_SAT_DTM_PACKET_0:
		len = 0;
		break;
	case HUBBLE_SAT_DTM_PACKET_4:
		len = 4;
		break;
	case HUBBLE_SAT_DTM_PACKET_9:
		len = 9;
		break;
	case HUBBLE_SAT_DTM_PACKET_13:
		len = 13;
		break;
	default:
		return -EINVAL;
	}

	hubble_rand_get((uint8_t *)buffer, len);

	ret = hubble_sat_packet_get(&packet, buffer, len);
	if (ret < 0) {
		HUBBLE_LOG_WARNING("Hubble Satellite dtm packet get failed");
		return ret;
	}

end:
	ret = hubble_sat_dtm_port_packet_send(&packet, channel);
	if (ret < 0) {
		HUBBLE_LOG_WARNING(
			"Hubble Satellite dtm packet transmission failed");
		return ret;
	}

	return 0;
}

int hubble_sat_dtm_power_set(int8_t power)
{
	return hubble_sat_dtm_port_power_set(power);
}

int hubble_sat_dtm_cw_start(uint8_t channel)
{
	return hubble_sat_dtm_port_cw_start(channel);
}

int hubble_sat_dtm_cw_stop(void)
{
	return hubble_sat_dtm_port_cw_stop();
}

#endif
