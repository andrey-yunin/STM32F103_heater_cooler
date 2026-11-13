/*
 * task_watchdog.c
 *
 *  Created on: Aug 19, 2026
 *      Author: andrey
 * Сбор отметок прогресса критических задач Heater/Cooler.
 * Обслуживает аппаратный IWDG, пока не достигнут порог отказа клиентов.
 *
 * Программный watchdog-supervisor Heater/Cooler.
 * Проверяет прогресс задач и выполняет фатальное отключение.
 */

// --- Зависимости ---
#include "tasks/task_watchdog.h"
#include "cmsis_os.h"
#include "main.h"

#include <stdbool.h>
#include <stdint.h>

/* Handle создан CubeMX в main.c. Обслуживает IWDG только supervisor. */
extern IWDG_HandleTypeDef hiwdg;

// --- Счётчики прогресса ---

/*
 * Каждый клиент изменяет только свой счётчик.
 * Supervisor читает значения, но не обнуляет их.
 */
static volatile uint32_t app_watchdog_heartbeats[APP_WDG_CLIENT_COUNT];

// --- Публикация прогресса ---

/*
 * Вызывается только соответствующей задачей-клиентом.
 * Не обслуживает IWDG и не обращается к RTOS.
 */
void AppWatchdog_Heartbeat(AppWatchdogClient_t client) {
	if ((uint32_t) client < (uint32_t) APP_WDG_CLIENT_COUNT) {
		app_watchdog_heartbeats[client]++;

	}
}

// --- Проверка всех клиентов ---

/*
 * Изменившийся счётчик сбрасывает пропуски только своего клиента.
 * Неизменившийся увеличивает число последовательных пропусков.
 * После достижения порога результат проверки становится отрицательным.
 */
static bool AppWatchdog_AllClientsProgressed(
		uint32_t previous[APP_WDG_CLIENT_COUNT]) {
	uint32_t alive_mask = 0UL;

	for (uint32_t i = 0U; i < (uint32_t) APP_WDG_CLIENT_COUNT; i++) {
		uint32_t current = app_watchdog_heartbeats[i];

		if (current != previous[i]) {
			alive_mask |= (1UL << i);
		}

		previous[i] = current;
	}

	return alive_mask == ((1UL << (uint32_t) APP_WDG_CLIENT_COUNT) - 1UL);
}

// --- Основной цикл supervisor ---

/*
 * Первое окно даёт клиентам время начать работу.
 * Порог пропусков действует и при старте: бесконечной поблажки нет.
 * При отказе Error_Handler отключает выходы и не возвращается.
 */
void app_start_task_watchdog(void *argument) {
	uint32_t previous[APP_WDG_CLIENT_COUNT] = { 0 };

	(void) argument;

	const uint32_t period_ticks = (APP_WATCHDOG_SUPERVISOR_PERIOD_MS
			* osKernelGetTickFreq()) / 1000U;

	/* Нулевой период недопустим. */
	if (period_ticks == 0U) {
		Error_Handler();
	}

	/*
	 * IWDG запущен до планировщика.
	 * Однократное обновление перед первым окном проверки.
	 * Прогресс клиентов здесь ещё не проверен.
	 */
	HAL_IWDG_Refresh(&hiwdg);

	for (;;) {
		/* Supervisor освобождает процессор на время ожидания. */
		if (osDelay(period_ticks) != osOK) {
			Error_Handler();
		}

		if (!AppWatchdog_AllClientsProgressed(previous)) {
			/* Отключаем выходы и останавливаемся без refresh. */
			Error_Handler();
		}

		/*
		 * Порог отказа не достигнут — обновляем IWDG.
		 * Один пропуск допускается; два подряд вызывают отказ.
		 */
		HAL_IWDG_Refresh(&hiwdg);
	}

}
