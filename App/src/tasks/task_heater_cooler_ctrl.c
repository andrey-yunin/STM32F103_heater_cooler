/*
 * task_heater_cooler_ctrl.c
 *
 *  Created on: Aug 19, 2026
 *      Author: andrey
 *
 *
 *
 *
 * Доменная задача Heater/Cooler.
 *
 * Ответственность задачи:
 *   - принимать HeaterCoolerCommand_t из domain queue;
 *   - применять SET_POWER, ENABLE и DISABLE;
 *   - выполнять board-wide SAFE_OFF;
 *   - контролировать RES каналов Пельтье;
 *   - фиксировать fault неисправного канала;
 *   - отправлять финальный DONE или NACK.
 *
 * Температурное регулирование здесь не выполняется.
 * Duty рассчитывается Дирижёром и приходит через SET_POWER.
 */

#include "tasks/task_heater_cooler_ctrl.h"
// --- Публикация прогресса доменной задачи ---
#include "tasks/task_watchdog.h"
#include "drivers/peltier_adc.h"
#include "app_config.h"
#include "app_queues.h"
#include "app_safety.h"
#include "can_protocol.h"
#include "cmsis_os.h"
#include "main.h"

#if APP_FAULT_HANDLER_TEST_HC_AFTER_ENABLE
#include "stm32f1xx_it.h"
#endif

#include "drivers/heater_outputs.h"
#include "drivers/peltier_pwm.h"
#include "drivers/peltier_res.h"

// --- Период обслуживания защиты ---

/*
 * Ограничивает ожидание очереди, чтобы задача периодически
 * проверяла RES даже при отсутствии команд.
 * Программный PWM для GPIO-нагревателей не используется.
 */

#define HEATER_COOLER_TASK_PERIOD_MS 10U

/*
 * В parsed command всегда копируются payload bytes 3..7:
 * четыре байта параметра и один резервный байт.
 */
#define HEATER_COOLER_COMMAND_DATA_LEN 5U

// --- Достоверность сохранённого измерения ---

/*
 * Описывает пригодность сохранённой пары для использования.
 * Не является состоянием ADC/DMA или неисправностью силового выхода.
 */
typedef enum {
	HEATER_COOLER_SAMPLE_EMPTY = 0, /* Успешных измерений ещё нет. */
	HEATER_COOLER_SAMPLE_VALID, /* Сохранена корректная пара. */
	HEATER_COOLER_SAMPLE_ERROR, /* Нет успешной пары; попытка завершилась ошибкой. */
	HEATER_COOLER_SAMPLE_STALE /* Превышен допустимый возраст данных. */
} HeaterCoolerSampleStatus_t;

// --- Последний результат измерения двух входов ---

/*
 * Хранит одну последнюю пару результатов, без накопления истории.
 *
 * Индекс 0: PA0, rank 1, логический канал Пельтье 1.
 * Индекс 1: PA1, rank 2, логический канал Пельтье 2.
 *
 * sample_started_ms — HAL tick при запуске успешного измерения,
 * а не время последующего копирования его результата.
 *
 * Использовать значения можно только при status == VALID
 * и после проверки их возраста.
 *
 * Структуру читает и изменяет только задача Heater/Cooler.
 * DMA и обработчики прерываний к ней не обращаются.
 */
typedef struct {
	uint16_t raw[PELTIER_ADC_CHANNEL_COUNT];
	uint16_t feedback_mV[PELTIER_ADC_CHANNEL_COUNT];
	uint32_t sample_started_ms;
	HeaterCoolerSampleStatus_t status;
} HeaterCoolerSample_t;

// --- Период измерений и допустимый возраст результата ---

/* Интервалы HAL tick в миллисекундах, не тики RTOS. */
#define HEATER_COOLER_ADC_PERIOD_MS 100U
#define HEATER_COOLER_ADC_MAX_AGE_MS 300U

// --- Хранилище последней пары и состояние обслуживания ---

/*
 * Единственный владелец — задача Heater/Cooler.
 * DMA пишет в отдельный буфер драйвера. Историю не накапливаем.
 */
static HeaterCoolerSample_t heater_cooler_sample = { .status =
		HEATER_COOLER_SAMPLE_EMPTY };

static bool heater_cooler_adc_prepared;
static bool heater_cooler_adc_pending;
static bool heater_cooler_adc_attempted;
static uint32_t heater_cooler_adc_attempt_ms;
static uint32_t heater_cooler_adc_started_ms;

// --- Результат последней завершённой попытки ---

/* IDLE: попыток ещё не было; READY: успех; ERROR: отказ обновления. */
static PeltierAdcResult_t heater_cooler_adc_last_result = PELTIER_ADC_IDLE;

// --- Регистрация отказа обновления ---

/*
 * Сохраняет прежнюю успешную пару и её время.
 * Пригодность сохранённой пары определяется отдельно по возрасту.
 */
static void HeaterCooler_RecordAdcError(void) {
	heater_cooler_adc_last_result = PELTIER_ADC_ERROR;

	if (heater_cooler_sample.status == HEATER_COOLER_SAMPLE_EMPTY) {
		heater_cooler_sample.status = HEATER_COOLER_SAMPLE_ERROR;
	}
}

// --- Публикация полного результата ---

/*
 * Вызывается только после READY. Сначала готовим всю пару локально.
 * При ошибке сохраняем прежнюю пару и её исходное время.
 */
static void HeaterCooler_StoreAdcFrame(const PeltierAdcFrame_t *frame) {
	HeaterCoolerSample_t sample = { 0 };

	for (uint8_t index = 0U; index < PELTIER_ADC_CHANNEL_COUNT; index++) {
		sample.raw[index] = frame->raw[index];

		if (!PeltierAdc_RawTo_mV(frame->raw[index],
				&sample.feedback_mV[index])) {
			HeaterCooler_RecordAdcError();
			return;
		}
	}

	sample.sample_started_ms = heater_cooler_adc_started_ms;

	sample.status =
			((uint32_t) (HAL_GetTick() - sample.sample_started_ms)
					>= HEATER_COOLER_ADC_MAX_AGE_MS) ?
					HEATER_COOLER_SAMPLE_STALE : HEATER_COOLER_SAMPLE_VALID;

	heater_cooler_sample = sample;
	heater_cooler_adc_last_result = PELTIER_ADC_READY;
}

// --- Обслуживание ADC без ожидания завершения измерения ---

/*
 * Вызывается на каждом проходе доменной задачи.
 * Одна попытка на период; пропущенные периоды не догоняем.
 * После ошибки повторно готовим ADC перед следующей попыткой.
 * HAL Init/Start/Stop синхронны, но цикла ожидания DMA здесь нет.
 * CAN, duty и неисправности силовых выходов не изменяем.
 */
static void HeaterCooler_ServiceAdc(void) {
	uint32_t now_ms = HAL_GetTick();

	if (AppSafety_IsResetPending()) {
		if (heater_cooler_adc_pending) {
			(void) PeltierAdc_CancelFrame();
		}

		heater_cooler_adc_pending = false;
		heater_cooler_adc_prepared = false;
		heater_cooler_sample.status = HEATER_COOLER_SAMPLE_ERROR;
		return;
	}

	if ((heater_cooler_sample.status == HEATER_COOLER_SAMPLE_VALID)
			&& ((uint32_t) (now_ms - heater_cooler_sample.sample_started_ms)
					>= HEATER_COOLER_ADC_MAX_AGE_MS)) {
		heater_cooler_sample.status = HEATER_COOLER_SAMPLE_STALE;
	}


#if APP_ADC_TEST_FIXED_FEEDBACK
	// --- Тестовая подстановка вместо реального измерения ---
	/*
	 * Проверяет путь RAM -> GET_STATUS -> CAN без аналогового сигнала.
	 * Период задаёт APP_ADC_TEST_REFRESH_MS; raw не является измерением.
	 * Между обновлениями время пары неизменно, ошибку определяет штатный код.
	 * Проверка reset выше сохраняется; выходами хук не управляет.
	 */
	if (!heater_cooler_adc_attempted
			|| ((uint32_t)(now_ms - heater_cooler_adc_attempt_ms)
					>= APP_ADC_TEST_REFRESH_MS)) {
		HeaterCoolerSample_t sample = {
			.raw = {0U, 0U},
			.feedback_mV = {1000U, 2000U},
			.sample_started_ms = now_ms,
			.status = HEATER_COOLER_SAMPLE_VALID
		};
		heater_cooler_sample = sample;
		heater_cooler_adc_attempted = true;
		heater_cooler_adc_attempt_ms = now_ms;
		heater_cooler_adc_last_result = PELTIER_ADC_READY;
	}
	return;
#endif


	if (heater_cooler_adc_pending) {
		PeltierAdcFrame_t frame;
		PeltierAdcResult_t result = PeltierAdc_PollFrame(&frame);

		if (result == PELTIER_ADC_BUSY) {
			return;
		}

		heater_cooler_adc_pending = false;

		if (result == PELTIER_ADC_READY) {
			HeaterCooler_StoreAdcFrame(&frame);
		} else {
			/* ERROR или неожиданный IDLE: нового измерения нет. */
			HeaterCooler_RecordAdcError();
			heater_cooler_adc_prepared = false;
		}

		return;
	}

	if (heater_cooler_adc_attempted
			&& ((uint32_t) (now_ms - heater_cooler_adc_attempt_ms)
					< HEATER_COOLER_ADC_PERIOD_MS)) {
		return;
	}

	/* Ограничиваем частоту попыток даже при отказе подготовки ADC. */
	heater_cooler_adc_attempted = true;
	heater_cooler_adc_attempt_ms = now_ms;

	if (!heater_cooler_adc_prepared) {
		heater_cooler_adc_prepared = PeltierAdc_Init();

		if (!heater_cooler_adc_prepared) {
			HeaterCooler_RecordAdcError();
			return;
		}
	}

	heater_cooler_adc_started_ms = HAL_GetTick();

	if (!PeltierAdc_StartFrame()) {
		HeaterCooler_RecordAdcError();
		heater_cooler_adc_prepared = false;
		return;
	}

	heater_cooler_adc_pending = true;
}

/*
 * Состояние четырёх логических каналов.
 *
 * channel 0 — GPIO heater sample disk;
 * channel 1 — Peltier local channel 0;
 * channel 2 — Peltier local channel 1;
 * channel 3 — GPIO heater scanner glass.
 */
static uint8_t heater_cooler_duty[CAN_HEATER_COOLER_CHANNELS_DEFAULT];

static bool heater_cooler_enabled[CAN_HEATER_COOLER_CHANNELS_DEFAULT];

/* Защёлкнутые причины неисправностей каждого логического канала. */
static uint8_t heater_cooler_fault_flags[CAN_HEATER_COOLER_CHANNELS_DEFAULT];

/*
 * Состояние аппаратного запуска PWM.
 *
 * После SAFE_OFF таймеры Пельтье остановлены.
 * Перед последующим ENABLE они должны быть запущены снова.
 */
static bool peltier_pwm_running;

/*
 * Согласует доменное состояние с подготовкой reset.
 * Эти переменные изменяет только доменная задача.
 * Fault latch сохраняется; запрет активации не снимается.
 */
static void HeaterCooler_SyncResetState(void) {
	if (!AppSafety_IsResetPending()) {
		return;
	}

	peltier_pwm_running = false;

	for (uint8_t channel = 0U; channel < CAN_HEATER_COOLER_CHANNELS_DEFAULT;
			channel++) {
		heater_cooler_duty[channel] = 0U;
		heater_cooler_enabled[channel] = false;
	}
}

/* Проверяет общий логический номер канала 0..3. */
static bool HeaterCooler_IsValidChannel(uint8_t channel) {
	return channel < CAN_HEATER_COOLER_CHANNELS_DEFAULT;
}

/*
 * Проверяет, относится ли логический канал к Пельтье.
 *
 * Каналы 1 и 2 используют локальные PWM-каналы 0 и 1.
 */
static bool HeaterCooler_IsPeltierChannel(uint8_t channel) {
	return (channel == HEATER_COOLER_CHANNEL_REAGENT_1)
			|| (channel == HEATER_COOLER_CHANNEL_REAGENT_2);
}

/*
 * Преобразует логический канал 1..2
 * в локальный индекс драйвера Пельтье 0..1.
 */
static uint8_t HeaterCooler_ToPeltierChannel(uint8_t channel) {
	return channel - HEATER_COOLER_CHANNEL_REAGENT_1;
}

/*
 * Проверяет, что команда не содержит параметров.
 *
 * ENABLE, DISABLE и SAFE_OFF используют только selector channel.
 * Все пять байт data должны быть нулевыми.
 */
static bool HeaterCooler_IsZeroParameter(const HeaterCoolerCommand_t *command) {
	if ((command == NULL)
			|| (command->data_len != HEATER_COOLER_COMMAND_DATA_LEN)) {
		return false;
	}

	for (uint8_t index = 0U; index < HEATER_COOLER_COMMAND_DATA_LEN; index++) {
		if (command->data[index] != 0U) {
			return false;
		}
	}

	return true;
}

/*
 * Читает duty из параметра SET_POWER.
 *
 * Формат параметра на CAN:
 *
 *   data[0] — duty 0..100%;
 *   data[1] — старший байт uint32 параметра;
 *   data[2] — старший байт uint32 параметра;
 *   data[3] — старший байт uint32 параметра;
 *   data[4] — резерв.
 *
 * Все байты, кроме data[0], должны быть нулевыми.
 */
static bool HeaterCooler_ReadDuty(const HeaterCoolerCommand_t *command,
		uint8_t *out_duty) {
	if ((command == NULL) || (out_duty == NULL)
			|| (command->data_len != HEATER_COOLER_COMMAND_DATA_LEN)) {
		return false;
	}

	if ((command->data[1] != 0U) || (command->data[2] != 0U)
			|| (command->data[3] != 0U) || (command->data[4] != 0U)) {
		return false;
	}

	if (command->data[0] > PELTIER_PWM_DUTY_MAX_PERCENT) {
		return false;
	}

	*out_duty = command->data[0];

	return true;
}

// --- Применение duty Пельтье ---

/*
 * Управляет только PWM-каналами Пельтье.
 * Разрешение канала проверяет вызывающий доменный обработчик.
 * GPIO-нагреватели не принимают duty.
 */
static bool HeaterCooler_ApplyDuty(uint8_t channel, uint8_t duty_percent) {
	if (!HeaterCooler_IsPeltierChannel(channel)) {
		return false;
	}

	return PeltierPwm_SetDuty(HeaterCooler_ToPeltierChannel(channel),
			duty_percent);
}

/*
 * Немедленно выключает один логический канал.
 *
 * Для Пельтье duty=0 оставляет второй канал работающим.
 * Поэтому здесь не вызывается общий AppSafety_AllOff().
 */
static bool HeaterCooler_ApplyChannelOff(uint8_t channel) {
	switch (channel) {
	case HEATER_COOLER_CHANNEL_SAMPLE_DISK:
		return HeaterOutputs_Disable(HEATER_OUTPUT_SAMPLE_DISK);

	case HEATER_COOLER_CHANNEL_REAGENT_1:
		return PeltierPwm_SetDuty(0U, 0U);

	case HEATER_COOLER_CHANNEL_REAGENT_2:
		return PeltierPwm_SetDuty(1U, 0U);

	case HEATER_COOLER_CHANNEL_SCANNER_GLASS:
		return HeaterOutputs_Disable(HEATER_OUTPUT_SCANNER_GLASS);

	default:
		return false;
	}
}

/*
 * PeltierPwm_Start запускает пару таймеров и возвращает общий результат.
 * При отказе считаем оба канала Пельтье недоступными до recovery/reset.
 */
static void HeaterCooler_LatchPwmStartFault(void) {
	/*
	 * Отказ запуска из-за подготовки reset — штатный запрет,
	 * а не неисправность PWM.
	 */
	if (AppSafety_IsResetPending()) {
		return;
	}

	PeltierPwm_Stop();
	peltier_pwm_running = false;

	heater_cooler_enabled[HEATER_COOLER_CHANNEL_REAGENT_1] = false;
	heater_cooler_enabled[HEATER_COOLER_CHANNEL_REAGENT_2] = false;

	heater_cooler_fault_flags[HEATER_COOLER_CHANNEL_REAGENT_1] |=
	CAN_HC_FAULT_PWM_START;
	heater_cooler_fault_flags[HEATER_COOLER_CHANNEL_REAGENT_2] |=
	CAN_HC_FAULT_PWM_START;
}

// --- Включение логического канала ---

/*
 * Нагреватель включается постоянным уровнем GPIO.
 * Пельтье включается с сохранённым duty; после SAFE_OFF
 * предварительно восстанавливается работа PWM-таймеров.
 * Проверка fault выполняется до вызова этой функции.
 */
static bool HeaterCooler_EnableChannel(uint8_t channel) {
	if (HeaterCooler_IsPeltierChannel(channel)) {
		// --- Восстановление PWM после общего отключения ---

		/*
		 * PeltierPwm_Start() запускает оба таймера с нулевым duty.
		 * После успешного запуска применяем duty выбранного канала.
		 */
		if (!peltier_pwm_running) {
			if (!PeltierPwm_Start()) {
				HeaterCooler_LatchPwmStartFault();
				return false;
			}

			peltier_pwm_running = true;
		}

		return PeltierPwm_SetDuty(HeaterCooler_ToPeltierChannel(channel),
				heater_cooler_duty[channel]);
	}

	// --- Прямое включение GPIO-нагревателя ---

	/* Явно преобразуем канал CAN в локальный enum драйвера. */
	switch (channel) {
	case HEATER_COOLER_CHANNEL_SAMPLE_DISK:
		return HeaterOutputs_Enable(HEATER_OUTPUT_SAMPLE_DISK);

	case HEATER_COOLER_CHANNEL_SCANNER_GLASS:
		return HeaterOutputs_Enable(HEATER_OUTPUT_SCANNER_GLASS);

	default:
		return false;
	}
}

/*
 * Проверяет RES-входы обоих каналов Пельтье.
 *
 * При active-low fault:
 *   - соответствующий PWM переводится в duty=0;
 *   - канал выключается;
 *   - fault фиксируется latch-ом;
 *   - повторный ENABLE блокируется.
 *
 * Остальные каналы не отключаются автоматически.
 * STB CAN-трансивера не изменяется.
 */
static void HeaterCooler_UpdateResFaults(void) {
	for (uint8_t peltier_channel = 0U;
			peltier_channel < PELTIER_RES_CHANNEL_COUNT; peltier_channel++) {
		uint8_t domain_channel = peltier_channel +
		HEATER_COOLER_CHANNEL_REAGENT_1;

		if (!PeltierRes_IsFault(peltier_channel)) {
			continue;
		}

		/*
		 * Сохраняем fault до разрешённого recovery.
		 * Автоматическое снятие защёлки не выполняется.
		 */
		/* Сохраняем RES, не стирая другие причины неисправности. */
		heater_cooler_fault_flags[domain_channel] |= CAN_HC_FAULT_RES;

		heater_cooler_enabled[domain_channel] = false;

		/*
		 * Отключаем только неисправный канал Пельтье.
		 */
		(void) PeltierPwm_SetDuty(peltier_channel, 0U);
	}
}

/*
 * Обрабатывает board-wide SAFE_OFF.
 *
 * SAFE_OFF сбрасывает duty и состояние разрешения всех каналов.
 * Fault latch при этом не очищается.
 */
static void HeaterCooler_HandleSafeOff(const HeaterCoolerCommand_t *command) {
	if (!HeaterCooler_IsZeroParameter(command)) {
		CAN_SendNack(command->cmd_code,
		CAN_ERR_INVALID_PARAM);
		return;
	}

	/*
	 * Выключаем все тепловые выходы.
	 * CAN-трансивер остаётся активным.
	 */
	AppSafety_AllOff();
	peltier_pwm_running = false;

	/*
	 * После SAFE_OFF все каналы выключены,
	 * а следующий SET_POWER только сохраняет duty.
	 */
	for (uint8_t channel = 0U; channel < CAN_HEATER_COOLER_CHANNELS_DEFAULT;
			channel++) {
		heater_cooler_duty[channel] = 0U;
		heater_cooler_enabled[channel] = false;
	}

	CAN_SendDone(command->cmd_code, 0U);
}

// --- Доменный статус одного канала ---

/*
 * Формирует GET_STATUS для уже проверенного канала.
 * Вызывается только доменной задачей после обновления RES.
 *
 * Показывает состояние управления, а не фактическую мощность нагрузки.
 * Защёлкнутая блокировка имеет приоритет над ENABLED.
 * Диагностика ADC в ответе сама по себе не меняет выход или latch.
 * ACK уже отправлен Dispatcher, здесь формируются DATA и DONE либо NACK.
 */
static void HeaterCooler_HandleGetStatus(const HeaterCoolerCommand_t *command) {
	uint8_t channel = command->channel;
	uint8_t data[6U];
	uint8_t duty_applied = 0U;
	uint8_t state = CAN_HC_STATE_OFF;
	uint16_t feedback_mV = CAN_HC_FEEDBACK_UNAVAILABLE_MV;
	uint8_t report_fault_flags = heater_cooler_fault_flags[channel];

	// --- Проверка параметров запроса ---

	/*
	 * GET_STATUS использует только selector канала.
	 * Ненулевые параметры и резервные байты отклоняются.
	 */
	if (!HeaterCooler_IsZeroParameter(command)) {
		CAN_SendNack(command->cmd_code, CAN_ERR_INVALID_PARAM);
		return;
	}

	// --- Чтение последнего успешного измерения ---

	/*
	 * Запрос Дирижёра не запускает ADC и не меняет расписание.
	 * Ошибка обновления не запрещает выдачу ещё пригодной пары.
	 * Недоступность ADC отражаем только в ответе, без изменения latch.
	 * SSR оставляет feedback=0xFFFF и не получает ADC fault.
	 */
	if (HeaterCooler_IsPeltierChannel(channel)) {
		uint32_t age_ms = (uint32_t) (HAL_GetTick()
				- heater_cooler_sample.sample_started_ms);

		if ((heater_cooler_sample.status == HEATER_COOLER_SAMPLE_VALID)
				&& (age_ms < HEATER_COOLER_ADC_MAX_AGE_MS)) {
			uint8_t index = HeaterCooler_ToPeltierChannel(channel);
			feedback_mV = heater_cooler_sample.feedback_mV[index];
		} else if (heater_cooler_sample.status != HEATER_COOLER_SAMPLE_EMPTY) {
			report_fault_flags |= CAN_HC_FAULT_ADC;
		}
	}

	// --- Состояние разрешения и применённый duty ---

	/*
	 * Выключенный или заблокированный канал сообщает duty=0.
	 * Для SSR значение 100 означает постоянный ON.
	 * ENABLED Пельтье допускает нулевой заданный duty.
	 */
	if (heater_cooler_fault_flags[channel] != CAN_HC_FAULT_NONE) {
		state = CAN_HC_STATE_FAULT;
	} else if (heater_cooler_enabled[channel]) {
		state = CAN_HC_STATE_ENABLED;

		if (HeaterCooler_IsPeltierChannel(channel)) {
			duty_applied = heater_cooler_duty[channel];
		} else {
			duty_applied = 100U;
		}
	}

	// --- Упаковка и завершение ответа ---

	/*
	 * Шесть байт помещаются в один DATA:
	 * channel, duty, feedback LE, fault_flags, state.
	 * EOT установлен, номер единственного фрагмента — 0.
	 */
	data[0] = channel;
	data[1] = duty_applied;
	data[2] = (uint8_t) (feedback_mV & 0xFFU);
	data[3] = (uint8_t) ((feedback_mV >> 8U) & 0xFFU);
	data[4] = report_fault_flags;
	data[5] = state;

	CAN_SendData(command->cmd_code, CAN_DATA_SEQ_EOT_MASK, data, sizeof(data));
	CAN_SendDone(command->cmd_code, channel);
}

#if APP_WATCHDOG_TEST_STALL_HC_AFTER_ENABLE
static void HeaterCooler_TestStallForWatchdog(uint8_t channel)
{
    if (channel != APP_WATCHDOG_TEST_STALL_HC_CHANNEL) {
        return;
    }

    /* W09: busy loop без heartbeat и без освобождения процессора.
     * Прерывания разрешены; supervisor должен вытеснить эту задачу. */
    for (;;) {
        __NOP();
    }
}
#endif

#if APP_FAULT_HANDLER_TEST_HC_AFTER_ENABLE
static void HeaterCooler_TestFaultAfterEnable(uint8_t channel)
{
    if (channel != APP_FAULT_HANDLER_TEST_HC_CHANNEL) {
        return;
    }

    /* По образцу Pumps: проверяем safe-off и аварийный цикл обработчика.
     * Это прямой вызов C-функции, не аппаратная генерация исключения. */
    HardFault_Handler();
}
#endif

/*
 * Обрабатывает одну доменную команду.
 */
static void HeaterCooler_HandleCommand(const HeaterCoolerCommand_t *command) {
	uint8_t channel;
	uint8_t duty_percent;

	/* Сначала исключаем обращение по пустому указателю. */
	if (command == NULL) {
		return;
	}

	/*
	 * Подготовка reset уже началась.
	 * Отклоняем очередную команду без возобновления управления.
	 */
	if (AppSafety_IsResetPending()) {
		HeaterCooler_SyncResetState();
		CAN_SendNack(command->cmd_code, CAN_ERR_DEVICE_BUSY);
		return;
	}

	/*
	 * SAFE_OFF не адресует отдельный канал
	 * и обрабатывается отдельно.
	 */
	if (command->cmd_code == CAN_CMD_HEATCTRL_SAFE_OFF) {
		HeaterCooler_HandleSafeOff(command);
		return;
	}

	channel = command->channel;

	/*
	 * Dispatcher уже выполняет эту проверку,
	 * но доменная задача повторяет её как защиту
	 * перед обращением к аппаратным таблицам.
	 */
	if (!HeaterCooler_IsValidChannel(channel)) {
		CAN_SendNack(command->cmd_code,
		CAN_ERR_HC_INVALID_CHANNEL);
		return;
	}

	/*
	 * Обновляем RES непосредственно перед обработкой команды,
	 * чтобы не разрешить ENABLE уже неисправного канала.
	 */
	HeaterCooler_UpdateResFaults();

	switch (command->cmd_code) {
	case CAN_CMD_HEATCTRL_SET_POWER:

		/*
		 * Номер канала уже проверен перед switch.
		 * Для GPIO-нагревателей SET_POWER недопустим:
		 * возвращаем NACK без изменения их выхода.
		 */
		if (!HeaterCooler_IsPeltierChannel(channel)) {
			CAN_SendNack(command->cmd_code, CAN_ERR_INVALID_PARAM);
			return;
		}

		// --- Проверка параметров и защиты ---

		/* Проверяем полный параметр и диапазон duty 0..100%. */
		if (!HeaterCooler_ReadDuty(command, &duty_percent)) {
			CAN_SendNack(command->cmd_code, CAN_ERR_INVALID_PARAM);
			return;
		}

		/* Любая защёлкнутая неисправность блокирует управление каналом. */
		if (heater_cooler_fault_flags[channel] != CAN_HC_FAULT_NONE) {
			CAN_SendNack(command->cmd_code, CAN_ERR_DEVICE_BUSY);
			return;
		}

		// --- Применение с учётом разрешения канала ---

		/*
		 * SET_POWER не включает запрещённый канал.
		 * Разрешённому каналу применяем duty сразу;
		 * выключенный физически удерживаем в нуле.
		 */
		if (heater_cooler_enabled[channel]) {
			if (!HeaterCooler_ApplyDuty(channel, duty_percent)) {
				CAN_SendNack(command->cmd_code, CAN_ERR_DEVICE_BUSY);
				return;
			}
		} else if (!HeaterCooler_ApplyChannelOff(channel)) {
			CAN_SendNack(command->cmd_code, CAN_ERR_DEVICE_BUSY);
			return;
		}

		// --- Заданный duty Пельтье ---

		/*
		 * Индексация по общему номеру канала.
		 * Рабочие элементы — 1 и 2; для нагревателей 0 и 3
		 * duty не применяется.
		 */

		heater_cooler_duty[channel] = duty_percent;

		CAN_SendDone(command->cmd_code, channel);
		break;

	case CAN_CMD_HEATCTRL_ENABLE:

		if (!HeaterCooler_IsZeroParameter(command)) {
			CAN_SendNack(command->cmd_code,
			CAN_ERR_INVALID_PARAM);
			return;
		}

		if (heater_cooler_fault_flags[channel] != CAN_HC_FAULT_NONE) {
			/*
			 * Команду отклоняем общим DEVICE_BUSY.
			 * Конкретные причины доступны через fault_flags в GET_STATUS.
			 */

			CAN_SendNack(command->cmd_code,
			CAN_ERR_DEVICE_BUSY);
			return;
		}

		if (!HeaterCooler_EnableChannel(channel)) {
			CAN_SendNack(command->cmd_code,
			CAN_ERR_DEVICE_BUSY);
			return;
		}

		heater_cooler_enabled[channel] = true;

#if APP_FAULT_HANDLER_TEST_HC_AFTER_ENABLE
        HeaterCooler_TestFaultAfterEnable(channel);
#endif

		CAN_SendDone(command->cmd_code, channel);

#if APP_WATCHDOG_TEST_STALL_HC_AFTER_ENABLE
        HeaterCooler_TestStallForWatchdog(channel);
#endif
		break;

	case CAN_CMD_HEATCTRL_DISABLE:

		if (!HeaterCooler_IsZeroParameter(command)) {
			CAN_SendNack(command->cmd_code,
			CAN_ERR_INVALID_PARAM);
			return;
		}

		if (!HeaterCooler_ApplyChannelOff(channel)) {
			CAN_SendNack(command->cmd_code,
			CAN_ERR_DEVICE_BUSY);
			return;
		}

		heater_cooler_enabled[channel] = false;

		CAN_SendDone(command->cmd_code, channel);
		break;

	case CAN_CMD_HEATCTRL_GET_STATUS:
		// --- Чтение доменного состояния ---
		/*
		 * Канал проверен, RES обновлён перед switch.
		 * Формирование ответа выполняет обработчик GET_STATUS.
		 */
		HeaterCooler_HandleGetStatus(command);
		break;

	case CAN_CMD_HEATCTRL_CHANNEL_SELF_TEST:

		/*
		 * Self-test относится к следующему уровню реализации.
		 */
		CAN_SendNack(command->cmd_code,
		CAN_ERR_UNKNOWN_CMD);
		break;

	default:

		/*
		 * Дополнительная защита от неизвестной команды,
		 * попавшей в domain queue.
		 */
		CAN_SendNack(command->cmd_code,
		CAN_ERR_UNKNOWN_CMD);
		break;
	}
}

void app_start_task_heater_cooler_ctrl(void *argument) {
	HeaterCoolerCommand_t command;

	(void) argument;

	/*
	 * Начальное состояние всех каналов — выключено.
	 */
	for (uint8_t channel = 0U; channel < CAN_HEATER_COOLER_CHANNELS_DEFAULT;
			channel++) {
		heater_cooler_duty[channel] = 0U;
		heater_cooler_enabled[channel] = false;
		heater_cooler_fault_flags[channel] = CAN_HC_FAULT_NONE;
	}

	/*
	 * GPIO-нагреватели переводятся в safe-off
	 * до обработки первой команды.
	 */
	HeaterOutputs_AllOff();

	/*
	 * Запускаем PWM Пельтье с duty=0.
	 *
	 * Даже при ошибке запуска задача остаётся активной,
	 * чтобы исполнитель мог отвечать по CAN.
	 */
	peltier_pwm_running = PeltierPwm_Start();

	if (!peltier_pwm_running) {
		AppSafety_AllOff();
		HeaterCooler_LatchPwmStartFault();
	}

	// --- Период обслуживания в тиках RTOS ---
	/*
	 * Сохраняем доменный интервал ожидания 10 мс.
	 * Это не общий idle-интервал CAN и Dispatcher.
	 */
	const uint32_t service_wait_ticks = (HEATER_COOLER_TASK_PERIOD_MS
			* osKernelGetTickFreq()) / 1000U;

	// --- Обслуживание защиты и команд ---

	for (;;) {
		osStatus_t queue_status;

		/*
		 * Проверяем RES независимо от наличия команд.
		 * Обнаруженный fault отключает соответствующий канал.
		 */

		HeaterCooler_UpdateResFaults();

		// --- Обслуживание измерительного тракта ---
		/*
		 * RES уже проверен. Получаем готовый кадр или запускаем
		 * очередное измерение, затем продолжаем обработку команд.
		 */
		HeaterCooler_ServiceAdc();

		queue_status = osMessageQueueGet(heater_cooler_queueHandle, &command,
		NULL, service_wait_ticks);

		// --- Обработка результата ожидания ---

		/*
		 * Полученную команду выполняем полностью.
		 * Timeout означает штатное отсутствие команды.
		 * Прочие ошибки очереди не подтверждают прогресс.
		 */
		if (queue_status == osOK) {
			HeaterCooler_HandleCommand(&command);
		} else if (queue_status != osErrorTimeout) {
			continue;
		}

		/*
		 * Reset мог быть принят во время обработки команды.
		 * После завершения обработчика согласуем программное состояние.
		 * Физическое повторное включение уже запрещено драйверами.
		 */
		HeaterCooler_SyncResetState();

		// --- Подтверждение завершённой итерации ---
		/*
		 * RES проверен, обработчик команды завершился
		 * либо очередь штатно осталась пустой.
		 * Fault канала не означает зависание самой задачи.
		 */
		AppWatchdog_Heartbeat(APP_WDG_CLIENT_HEATER_COOLER);
	}

}
