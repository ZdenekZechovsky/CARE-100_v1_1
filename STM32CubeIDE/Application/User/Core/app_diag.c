/*
 * app_diag.c
 *
 *  Created on: 20. 11. 2026
 *      Author: zdenek.zechovsky
 */
#include "app_diag.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>
#include <stdatomic.h>

static AppDiagSnapshot_t s_diag;
static osMutexId_t s_diag_mutex;

static volatile uint8_t s_cpu_load_pct = 0;

#if (configGENERATE_RUN_TIME_STATS == 1)
static uint32_t s_last_cyccnt  = 0;
static uint64_t s_total_cycles = 0;

void configureTimerForRunTimeStats(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55; /* Odemknutí přístupu k DWT na Cortex-M7 */
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    s_last_cyccnt  = 0;
    s_total_cycles = 0;
}

unsigned long getRunTimeCounterValue(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();

    uint32_t now  = DWT->CYCCNT;
    uint32_t diff = now - s_last_cyccnt;
    s_last_cyccnt  = now;
    s_total_cycles += diff;
    unsigned long scaled = (unsigned long)(s_total_cycles >> 12);

    if (primask == 0U) {
        __enable_irq();
    }
    return scaled;
}
#endif

uint8_t AppDiag_UpdateCpuLoad(void)
{
#if (configGENERATE_RUN_TIME_STATS == 1) && (configUSE_TRACE_FACILITY == 1)
    static uint32_t prev_idle_time  = 0;
    static uint32_t prev_total_time = 0;
    static TaskHandle_t idle_handle = NULL;

    if (idle_handle == NULL) {
        idle_handle = xTaskGetHandle("IDLE");
        if (idle_handle == NULL) {
            return s_cpu_load_pct;
        }
    }

    TaskStatus_t idle_status;
    vTaskGetInfo(idle_handle, &idle_status, pdFALSE, eInvalid);
    uint32_t total_time = (uint32_t)getRunTimeCounterValue();

    uint32_t delta_idle  = idle_status.ulRunTimeCounter - prev_idle_time;
    uint32_t delta_total = total_time - prev_total_time;

    prev_idle_time  = idle_status.ulRunTimeCounter;
    prev_total_time = total_time;

    if (delta_total > 0U) {
        if (delta_idle >= delta_total) {
            s_cpu_load_pct = 0U;
        } else {
            s_cpu_load_pct = (uint8_t)(100U - ((delta_idle * 100U) / delta_total));
        }
    }
#endif
    return s_cpu_load_pct;
}

void AppDiag_Init(void)
{
    memset(&s_diag, 0, sizeof(s_diag));

    const osMutexAttr_t mutex_attr = {
        .name = "diagMutex",
        .attr_bits = osMutexPrioInherit
    };
    s_diag_mutex = osMutexNew(&mutex_attr);
}

void AppDiag_SetThreadIds(const AppThreads_t *threads)
{
    if (osMutexAcquire(s_diag_mutex, osWaitForever) == osOK)
    {
        s_diag.threads = *threads;
        osMutexRelease(s_diag_mutex);
    }
}

/* Funkce se volá pouze v momentě, kdy přijde UDP požadavek na stav */
void AppDiag_GetSnapshot(AppDiagSnapshot_t *out_snap)
{
    if (osMutexAcquire(s_diag_mutex, osWaitForever) == osOK)
    {
    	/* Dynamické metriky počítáme až na vyžádání (šetří CPU v běžném provozu) */
    	s_diag.uptime_ms           = xTaskGetTickCount() * portTICK_PERIOD_MS;
    	s_diag.free_heap_bytes     = (uint32_t)xPortGetFreeHeapSize();
    	s_diag.min_free_heap_bytes = (uint32_t)xPortGetMinimumEverFreeHeapSize();

    	if (s_diag.threads.udp_server_task != NULL) {
    		s_diag.stack_free_udp_srv = (uint16_t)osThreadGetStackSpace(s_diag.threads.udp_server_task);
    	}

    	if (s_diag.threads.udp_FlightData_rx_task != NULL) {
    		s_diag.stack_free_udp_FlightData_rx = (uint16_t)osThreadGetStackSpace(s_diag.threads.udp_FlightData_rx_task);
    	}

    	if (s_diag.threads.udp_AudioData_rx_task != NULL) {
    		s_diag.stack_free_udp_AudioData_rx = (uint16_t)osThreadGetStackSpace(s_diag.threads.udp_AudioData_rx_task);
    	}

    	if (s_diag.threads.udp_VideoData_rx_task != NULL) {
    		s_diag.stack_free_udp_VideoData_rx = (uint16_t)osThreadGetStackSpace(s_diag.threads.udp_VideoData_rx_task);
    	}

    	if (s_diag.threads.spi_FlightData_task != NULL) {
    		s_diag.stack_free_spi_FlightData = (uint16_t)osThreadGetStackSpace(s_diag.threads.spi_FlightData_task);
    	}

    	if (s_diag.threads.eth_if_task != NULL) {
    		s_diag.stack_free_eth_if = (uint16_t)osThreadGetStackSpace(s_diag.threads.eth_if_task);
    	}

    	if (s_diag.threads.eth_link_task != NULL) {
    		s_diag.stack_free_eth_link = (uint16_t)osThreadGetStackSpace(s_diag.threads.eth_link_task);
    	}

    	if (s_diag.threads.tcpip_task != NULL) {
    		s_diag.stack_free_tcpip = (uint16_t)osThreadGetStackSpace(s_diag.threads.tcpip_task);
    	}

    	s_diag.cpu_load_percent = s_cpu_load_pct;

        *out_snap = s_diag;
        osMutexRelease(s_diag_mutex);
    }
}


