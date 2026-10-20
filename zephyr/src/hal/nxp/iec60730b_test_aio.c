/*
 * Copyright 2025-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include "iec60730b_test.h"

/*
 * Some NXP SoC register headers (pulled in transitively by the Zephyr driver
 * headers above, e.g. on RT600/RT500) define a short object-like macro "CMP"
 * for the analog comparator peripheral instance. That collides with the "CMP"
 * field of the STM register-layout struct in the iec60730b bare-metal library
 * (iec60730b_types.h), breaking its compilation.
 * So drop the macro here before the library headers are included.
 */
#ifdef CMP
#undef CMP
#endif

#include <iec60730b.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/logging/log.h>

#ifdef CONFIG_IEC60730B_TEST_AIO

LOG_MODULE_REGISTER(test_aio, CONFIG_IEC60730B_TEST_AIO_LOG_LEVEL);

/* ADC Types
 * CONFIG_ADC_MCUX_12B1MSPS_SAR  RT1050,RT1060
 * CONFIG_ADC_MCUX_ADC12         KE17Z512,KE1xZ,KE1xF
 * CONFIG_ADC_MCUX_ADC16         mcxc242,mcxc444,mcxe247,KV11,K32L2x,K22F
 * CONFIG_ADC_MCUX_GAU           RW612 (Not supported by the bare-metal library)
 * CONFIG_ADC_MCUX_LPADC         LPC55S36,mcxaxx6,mcxa15x,RT1170
 * CONFIG_ADC_MCUX_SAR_ADC       iMX93,mcxe31b
 */

/* The conversion is polled, bound the wait so a stalled ADC cannot hang the test.
 * Must exceed the conversion time, a limit that expires early fails a healthy channel.
 */
#define AIO_POLL_LIMIT 10000U

#ifdef CONFIG_ADC_MCUX_LPADC

#include <fsl_lpadc.h>

/* Software trigger 0, the only trigger this test uses. */
#define AIO_LPADC_TRIGGER0      0U
#define AIO_LPADC_TRIGGER0_MASK BIT(AIO_LPADC_TRIGGER0)

/* Bit 5 of the devicetree input number selects the B side of the channel pair. */
#define AIO_LPADC_SIDE_B 0x20U

/* The only interrupt the Zephyr driver arms. kLPADC_FIFOWatermarkInterruptEnable, used on
 * single FIFO parts, is a deprecated alias of this same enumerator.
 */
#define AIO_LPADC_DRIVER_IE kLPADC_FIFO0WatermarkInterruptEnable

/* The LPADC takes the input select from its own devicetree property. */
#define AIO_CHANNEL_INPUT(ch) ((ch)->spec.channel_cfg.input_positive)

#endif /* CONFIG_ADC_MCUX_LPADC */

#ifdef CONFIG_ADC_MCUX_ADC12

#include <fsl_adc12.h>

/* The Zephyr driver only ever converts through channel group 0. */
#define AIO_ADC12_CHANNEL_GROUP 0U

/* ADCH all ones leaves the module idle: no conversion is started and COCO stays clear. */
#define AIO_ADC12_CHANNEL_IDLE (ADC_SC1_ADCH_MASK >> ADC_SC1_ADCH_SHIFT)

/* The ADC12 driver takes the channel identifier straight as SC1[ADCH]. */
#define AIO_CHANNEL_INPUT(ch) ((ch)->spec.channel_id)

#endif /* CONFIG_ADC_MCUX_ADC12 */

/*******************************************************************************
 * Functions
 ******************************************************************************/
#if defined(CONFIG_ADC_MCUX_LPADC) || defined(CONFIG_ADC_MCUX_ADC12)
/*
 * Mirror of struct mcux_lpadc_config and struct mcux_adc12_config from
 * zephyr/drivers/adc/. Both start with the peripheral base address, which is all
 * this test needs.
 */
struct iec60730b_adc_config {
	ADC_Type *base;
};

/*
 * Runs one conversion through the certified FS_AIO_ routines and stores the raw
 * result. The channel must already have been set up.
 */
static int iec60730b_test_aio_convert(const struct iec60730b_adc_channel *channel, uint32_t *raw)
{
	const struct iec60730b_adc_config *cfg = channel->spec.dev->config;
	ADC_Type *base = cfg->base;
	const uint8_t input = AIO_CHANNEL_INPUT(channel);
	uint32_t poll = AIO_POLL_LIMIT;
	unsigned int key;
	bool triggered;
#if defined(CONFIG_ADC_MCUX_LPADC)
	const uint32_t cmd_index = (uint32_t)channel->spec.channel_id + 1U;
	/* Command buffer number, 1 based, 0 would disable the trigger. */
	const uint8_t cmd = (uint8_t)cmd_index;
	lpadc_conv_trigger_config_t trigger_config;
	fs_aio_test_a1_t aio = {
		.AdcChannel = input & ADC_CMDL_ADCH_MASK,
		.SideSelect = (input & AIO_LPADC_SIDE_B) ? 1U : 0U,
		.commandBuffer = cmd,
		.softwareTriggerEvent = AIO_LPADC_TRIGGER0_MASK,
		.state = FS_AIO_INIT,
	};

	/* The trigger command ID is one-based and must address a real command buffer. */
	if (cmd_index > ADC_CMD_COUNT) {
		return IEC60730B_TEST_NOT_SUPPORTED;
	}

	/* FS_AIO_ReadResult_A1() reads RESFIFO unsigned, it drops the 13 bit mode sign
	 * that bit 15 carries, so a negative sample would read as a large positive one.
	 */
	if (channel->spec.channel_cfg.differential) {
		return IEC60730B_TEST_NOT_SUPPORTED;
	}

#if !(defined(FSL_FEATURE_LPADC_HAS_B_SIDE_CHANNELS) && (FSL_FEATURE_LPADC_HAS_B_SIDE_CHANNELS == 1U))
	if (aio.SideSelect != 0U) {
		/* This LPADC has no B side channels. */
		return IEC60730B_TEST_NOT_SUPPORTED;
	}
#endif

	LPADC_GetDefaultConvTriggerConfig(&trigger_config);
	trigger_config.targetCommandId = cmd;

	/* The global interrupt lock only guards the register mutation below: masking the
	 * driver interrupts, retargeting software trigger 0 and kicking off the conversion
	 * must not be interleaved with the Zephyr ADC ISR. Once the driver interrupts are
	 * masked the ISR cannot touch RESFIFO, so the lock is released before the bounded
	 * poll to keep the critical section short and interrupt latency low.
	 */
	key = irq_lock();
	/* Masked for the conversion, the driver ISR has no buffer outside adc_read_dt(). */
	LPADC_DisableInterrupts(base, AIO_LPADC_DRIVER_IE);

	/* Points software trigger 0 at the command buffer, TCTRL[0].TCMD = cmd. */
	LPADC_SetConvTriggerConfig(base, AIO_LPADC_TRIGGER0, &trigger_config);

	/* InputSet_A1() ORs the channel and side into CMDL and then writes SWTRIG, which
	 * starts the conversion.
	 */
	triggered = (FS_AIO_InputSet_A1(&aio, (fs_aio_a1_t *)base) == FS_AIO_PROGRESS);
	irq_unlock(key);

	/* ReadResult_A1() polls RESFIFO and completes once its VALID bit is set, so the loop
	 * must keep calling it until then. The driver interrupts stay masked (they are
	 * restored below), so the poll runs safely without holding the global lock.
	 */
	if (triggered) {
		while ((FS_AIO_ReadResult_A1(&aio, (fs_aio_a1_t *)base) != FS_AIO_SCAN_COMPLETE) &&
		       (poll-- != 0U)) {
		}
	}

	if (aio.state != FS_AIO_SCAN_COMPLETE) {
		/* Drop a conversion that is still in flight: once the interrupts below are
		 * restored, its result would reach the driver ISR, which has no buffer on this
		 * path, and would also be consumed as the first sample of the next adc_read_dt().
		 * Same disable, reset, enable sequence the driver uses to abort a read.
		 */
		LPADC_Enable(base, false);
#if (defined(FSL_FEATURE_LPADC_FIFO_COUNT) && (FSL_FEATURE_LPADC_FIFO_COUNT == 2U))
		LPADC_DoResetFIFO0(base);
#else
		LPADC_DoResetFIFO(base);
#endif
		LPADC_Enable(base, true);
	}

	key = irq_lock();
	LPADC_EnableInterrupts(base, AIO_LPADC_DRIVER_IE);
	irq_unlock(key);
#else /* CONFIG_ADC_MCUX_ADC12 */
	fs_aio_test_a23468_t aio = {
		.AdcChannel = input,
		.state = FS_AIO_INIT,
	};
	const adc12_channel_config_t idle_config = {
		.channelNumber = AIO_ADC12_CHANNEL_IDLE,
		.enableInterruptOnConversionCompleted = false,
	};

	if (input > (ADC_SC1_ADCH_MASK >> ADC_SC1_ADCH_SHIFT)) {
		return IEC60730B_TEST_NOT_SUPPORTED;
	}

	/* Every SC1A write starts a conversion and FS_AIO_InputSet_A8() preserves the rest of
	 * the register, so park the module idle with AIEN cleared first: the driver interrupt
	 * would otherwise store this result through a buffer pointer that is only valid for the
	 * duration of an adc_read_dt() call.
	 */
	key = irq_lock();
	ADC12_SetChannelConfig(base, AIO_ADC12_CHANNEL_GROUP, &idle_config);
	triggered = (FS_AIO_InputSet_A8(&aio, (fs_aio_a8_t *)base) == FS_AIO_PROGRESS);
	irq_unlock(key);

	/* ReadResult_A8() completes once SC1A[COCO] is set, so keep calling it until then.
	 * Reading RA clears COCO.
	 */
	if (triggered) {
		while ((FS_AIO_ReadResult_A8(&aio, (fs_aio_a8_t *)base) != FS_AIO_SCAN_COMPLETE) &&
		       (poll-- != 0U)) {
		}
	}
#endif /* CONFIG_ADC_MCUX_LPADC */

	if (aio.state != FS_AIO_SCAN_COMPLETE) {
		/* Could not read channel */
		return IEC60730B_TEST_AIO_ERROR;
	}

	*raw = aio.RawResult;

	return IEC60730B_TEST_OK;
}
#endif /* CONFIG_ADC_MCUX_LPADC || CONFIG_ADC_MCUX_ADC12 */

int iec60730b_test_aio(const struct iec60730b_adc_channel *channel)
{
#if !defined(CONFIG_ADC_MCUX_LPADC) && !defined(CONFIG_ADC_MCUX_ADC12)
	/* Only these ADCs are mapped to the certified FS_AIO_ conversion routines. */
	ARG_UNUSED(channel);

	return IEC60730B_TEST_NOT_SUPPORTED;
#else
	const uint8_t input = AIO_CHANNEL_INPUT(channel);
	FS_RESULT adc_test_state = FS_AIO_SCAN_COMPLETE;
	fs_aio_limits_t limits = {
		.low = channel->limit_low,
		.high = channel->limit_high,
	};
	FS_RESULT limit_ret;
	int32_t measured_mv;
	uint32_t raw;
	int err;

	/* Check if the ADC device is ready */
	if (!adc_is_ready_dt(&channel->spec)) {
		return IEC60730B_TEST_NOT_SUPPORTED;
	}

	/* Both certified routines yield a plain 12 bit single ended sample: the LPADC one
	 * shifts RESFIFO right by three, and the ADC12 conversion runs at the CFG1[MODE] its
	 * driver installs at init because only adc_read_dt() reprograms it. Meanwhile
	 * adc_raw_to_millivolts_dt() scales by the devicetree resolution.
	 */
	if (channel->spec.resolution != 12U) {
		return IEC60730B_TEST_NOT_SUPPORTED;
	}

	err = adc_channel_setup_dt(&channel->spec);
	if (err < 0) {
		/* Could not setup channel */
		return IEC60730B_TEST_AIO_ERROR;
	}

	err = iec60730b_test_aio_convert(channel, &raw);
	if (err != IEC60730B_TEST_OK) {
		return err;
	}

	/* Convert the raw result to millivolts, applying the configured channel gain. */
	measured_mv = (int32_t)raw;

	err = adc_raw_to_millivolts_dt(&channel->spec, &measured_mv);
	if (err < 0) {
		/* Could not convert the raw result */
		return IEC60730B_TEST_AIO_ERROR;
	}

	LOG_DBG("input %u raw %u measured %d mV, limits %u..%u", input, raw, measured_mv,
		limits.low, limits.high);

	/* Limits and the measured value are both in mV; the limit check is unit agnostic. */
	limit_ret = FS_AIO_LimitCheck((uint32_t)measured_mv, &limits, &adc_test_state);
	if (limit_ret != FS_PASS) {
		/* Voltage limit check did not pass, return error */
		LOG_ERR("input %u measured %d mV outside %u..%u", input, measured_mv, limits.low,
			limits.high);
		return IEC60730B_TEST_AIO_ERROR;
	}
	return IEC60730B_TEST_OK;
#endif /* !CONFIG_ADC_MCUX_LPADC && !CONFIG_ADC_MCUX_ADC12 */
}
#endif /* CONFIG_IEC60730B_TEST_AIO */
