/*
 * peltier_adc.c
 *
 *  Created on: Aug 19, 2026
 *      Author: andrey
 *
 * Драйвер чтения ADC feedback двух каналов Пельтье.
 *
 * Используется стандартная схема STM32:
 *
 *   ADC1 regular scan
 *        |
 *        | rank 1: PA0
 *        | rank 2: PA1
 *        v
 *   ADC1->DR
 *        |
 *        | DMA request после каждого преобразования
 *        v
 *   peltier_adc_dma_buffer[0..1]
 *
 * DMA не определяет номер канала самостоятельно.
 * Привязка к каналу обеспечивается фиксированным порядком
 * rank в конфигурации ADC и порядком записи DMA в память.
 *
 *
 */

#include "drivers/peltier_adc.h"

#include "main.h"

#include <stddef.h>

/* ADC1 объявлен CubeMX в main.c. */
extern ADC_HandleTypeDef hadc1;

/*
 * Значение-заполнитель DMA-буфера.
 *
 * До начала преобразования оба элемента получают 0xFFFF.
 * После полного DMA-кадра каждый элемент обязан находиться
 * в диапазоне 0..4095.
 */
#define PELTIER_ADC_DMA_INVALID_RAW 0xFFFFU

/*
 * Буфер DMA должен быть статическим:
 * DMA продолжает обращаться к нему после выхода
 * из функции HAL_ADC_Start_DMA().
 *
 * volatile указывает компилятору, что содержимое буфера
 * может изменяться аппаратно без выполнения инструкций CPU.
 */
static volatile uint16_t peltier_adc_dma_buffer[PELTIER_ADC_CHANNEL_COUNT];

/*
 * Эти флаги изменяются из DMA callback и читаются
 * из основного кода драйвера.
 */
static volatile bool peltier_adc_dma_complete;
static volatile bool peltier_adc_dma_error;
static volatile bool peltier_adc_transfer_active;

// --- Готовность измерительного тракта ---

/* Меняется только задачей-владельцем, не из DMA callback. */
static bool peltier_adc_initialized;

// --- Время начала текущей попытки ---

/* Используется для проверки тайм-аута без ожидания в цикле. */
static uint32_t peltier_adc_start_ms;


// --- Подготовка ADC перед измерениями ---

/*
 * Не запускает измерение и не меняет конфигурацию каналов.
 * Готовность подтверждается успешной калибровкой и остановкой.
 * Повторная подготовка допускается только вне активной передачи.
 */
bool PeltierAdc_Init(void) {
	HAL_StatusTypeDef calibration_status;
	HAL_StatusTypeDef stop_status;

	if (peltier_adc_transfer_active) {
		return false;
	}

	peltier_adc_initialized = false;

	if ((hadc1.Instance != ADC1) || (hadc1.DMA_Handle == NULL)) {
		return false;
	}

	/* Калибровку начинаем только после подтверждённой остановки. */
	if (HAL_ADC_Stop_DMA(&hadc1) != HAL_OK) {
		return false;
	}

	peltier_adc_dma_complete = false;
	peltier_adc_dma_error = false;

	calibration_status = HAL_ADCEx_Calibration_Start(&hadc1);

	/* Остановка выполняется также при ошибке калибровки. */
	stop_status = HAL_ADC_Stop_DMA(&hadc1);

	peltier_adc_initialized = (calibration_status == HAL_OK)
			&& (stop_status == HAL_OK);

	return peltier_adc_initialized;
}

// --- Завершение аппаратного обмена ---

/*
 * Закрывает приём callback и останавливает ADC/DMA.
 * Если остановка не подтверждена, новые измерения запрещаются
 * до успешного PeltierAdc_Init().
 */
static bool PeltierAdc_StopTransfer(void)
{
    uint32_t primask = __get_PRIMASK();

    __disable_irq();
    peltier_adc_transfer_active = false;
    __DMB();
    __set_PRIMASK(primask);

    HAL_StatusTypeDef status = HAL_ADC_Stop_DMA(&hadc1);

    peltier_adc_dma_complete = false;
    peltier_adc_dma_error = false;

    if (status != HAL_OK) {
        peltier_adc_initialized = false;
        return false;
    }

    return true;
}

// --- Запуск одного полного кадра ---

/*
 * Запускает два преобразования PA0/PA1 и сразу возвращается.
 * До получения или отмены результата повторный запуск запрещён.
 * Состояние выходов и CAN здесь не изменяется.
 */
bool PeltierAdc_StartFrame(void)
{
    if (!peltier_adc_initialized || peltier_adc_transfer_active) {
        return false;
    }

    for (uint8_t index = 0U;
            index < PELTIER_ADC_CHANNEL_COUNT; index++) {
        peltier_adc_dma_buffer[index] = PELTIER_ADC_DMA_INVALID_RAW;
    }

    peltier_adc_dma_complete = false;
    peltier_adc_dma_error = false;
    peltier_adc_start_ms = HAL_GetTick();
    peltier_adc_transfer_active = true;
    __DMB();

    if (HAL_ADC_Start_DMA(&hadc1,
            (uint32_t *)(void *)peltier_adc_dma_buffer,
            PELTIER_ADC_CHANNEL_COUNT) != HAL_OK) {
        /* Неуспешный запуск также требует остановки перед повтором. */
        (void)PeltierAdc_StopTransfer();
        return false;
    }

    return true;
}

// --- Проверка результата без ожидания DMA ---

/*
 * BUSY: вызывающая задача продолжает свою работу и проверяет позже.
 * READY: полный проверенный кадр передан один раз.
 * ERROR: попытка завершена без достоверного результата.
 * При NULL возвращается ERROR без отмены текущего обмена.
 */
PeltierAdcResult_t PeltierAdc_PollFrame(PeltierAdcFrame_t *out_frame)
{
    if ((out_frame == NULL) || !peltier_adc_initialized) {
        return PELTIER_ADC_ERROR;
    }

    if (!peltier_adc_transfer_active) {
        return PELTIER_ADC_IDLE;
    }

    uint32_t now_ms = HAL_GetTick();
    uint32_t primask = __get_PRIMASK();

    __disable_irq();
    bool complete = peltier_adc_dma_complete;
    bool error = peltier_adc_dma_error;

    /*
     * Уже готовый кадр проверяем независимо от задержки вызова Poll.
     * Unsigned-разность сохраняет работу при переполнении HAL tick.
     */
    if (!complete && !error
            && ((uint32_t)(now_ms - peltier_adc_start_ms)
                    < PELTIER_ADC_DMA_TIMEOUT_MS)) {
        __set_PRIMASK(primask);
        return PELTIER_ADC_BUSY;
    }

    /* Снимок результата и закрытие callback выполняются неделимо. */
    uint32_t remaining = __HAL_DMA_GET_COUNTER(hadc1.DMA_Handle);
    peltier_adc_transfer_active = false;
    __DMB();
    __set_PRIMASK(primask);

    bool stopped = PeltierAdc_StopTransfer();

    if (!stopped || error || !complete || (remaining != 0U)) {
        return PELTIER_ADC_ERROR;
    }

    /*
     * Сначала проверяем оба значения во временном кадре.
     * Частичный результат в out_frame не записываем.
     */
    __DMB();
    PeltierAdcFrame_t frame;

    for (uint8_t index = 0U;
            index < PELTIER_ADC_CHANNEL_COUNT; index++) {
        frame.raw[index] = peltier_adc_dma_buffer[index];

        if (frame.raw[index] > PELTIER_ADC_MAX_RAW) {
            return PELTIER_ADC_ERROR;
        }
    }

    *out_frame = frame;
    return PELTIER_ADC_READY;
}

// --- Отмена текущего измерения ---

/*
 * Останавливает передачу и отбрасывает результат.
 * Повторная отмена при отсутствии кадра безопасна.
 * Не снимает неисправности каналов и не управляет выходами.
 */
bool PeltierAdc_CancelFrame(void)
{
    if (!peltier_adc_initialized) {
        return false;
    }

    if (!peltier_adc_transfer_active) {
        return true;
    }

    return PeltierAdc_StopTransfer();
}

// --- Пересчёт готового результата в милливольты ---

/*
 * Пересчитывает уже полученное значение ADC.
 * Измерение не запускает, состоянием ADC и выходов не управляет.
 * При ошибке значение по out_mV не изменяется.
 */
bool PeltierAdc_RawTo_mV(uint16_t raw, uint16_t *out_mV)
{
    if ((out_mV == NULL) || (raw > PELTIER_ADC_MAX_RAW)) {
        return false;
    }

    *out_mV = (uint16_t)(((uint32_t)raw * PELTIER_ADC_VDDA_MV
            + (PELTIER_ADC_MAX_RAW / 2U)) / PELTIER_ADC_MAX_RAW);

    return true;
}

/*
 * Callback вызывается HAL после полного DMA-переноса.
 *
 * К этому моменту DMA уже записал оба значения:
 * raw[0] соответствует rank 1,
 * raw[1] соответствует rank 2.
 */
void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *hadc) {
	if ((hadc == &hadc1) && peltier_adc_transfer_active) {
		/*
		 * Барьер памяти гарантирует, что записи DMA в буфер
		 * наблюдаются CPU до обработки флага завершения.
		 */
		__DMB();

		peltier_adc_dma_complete = true;
	}
}

/*
 * Callback ошибки ADC или DMA.
 *
 * Ошибочный или неполный кадр никогда не передаётся
 * вызывающему коду как достоверное измерение.
 */
void HAL_ADC_ErrorCallback(ADC_HandleTypeDef *hadc) {
	if ((hadc == &hadc1) && peltier_adc_transfer_active) {
		peltier_adc_dma_error = true;
	}
}



