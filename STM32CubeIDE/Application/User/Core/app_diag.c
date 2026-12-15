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

        *out_snap = s_diag;
        osMutexRelease(s_diag_mutex);
    }
}


