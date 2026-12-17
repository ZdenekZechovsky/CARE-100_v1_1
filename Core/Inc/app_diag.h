/*
 * app_diag.h
 *
 *  Created on: 20. 11. 2026
 *      Author: zdenek.zechovsky
 */

#ifndef APP_DIAG_H
#define APP_DIAG_H

#include <stdint.h>
#include "cmsis_os.h"
#include "lwip/err.h"

/* Identifikátory vláken uložené pro pozdější kontrolu stacku a stavu */
typedef struct {
	osThreadId_t udp_server_task;
	osThreadId_t udp_AudioData_rx_task;
	osThreadId_t udp_VideoData_rx_task;
	osThreadId_t udp_FlightData_rx_task;
	osThreadId_t spi_FlightData_task;

	/* Systémová vlákna LwIP a Ethernetu */
	osThreadId_t eth_if_task;
	osThreadId_t eth_link_task;
	osThreadId_t tcpip_task;
} AppThreads_t;

/* Kompletní diagnostická struktura aplikace */
typedef struct {
    AppThreads_t  threads;

    /* Běhové čítače a metriky */
    uint32_t uptime_ms;
    uint32_t rx_valid_packets;
    uint32_t rx_invalid_packets;
    uint32_t tx_packets;

    /* Paměťové metriky (dopočítávají se až při dotazu) */
    uint32_t free_heap_bytes;
    uint32_t min_free_heap_bytes;
    uint16_t stack_free_udp_srv;
    uint16_t stack_free_udp_AudioData_rx;
    uint16_t stack_free_udp_VideoData_rx;
    uint16_t stack_free_udp_FlightData_rx;
    uint16_t stack_free_spi_FlightData;
    uint16_t stack_free_eth_if;
    uint16_t stack_free_eth_link;
    uint16_t stack_free_tcpip;
    /* Poslední změřené vytížení CPU (0..100 %) */
    uint8_t  cpu_load_percent;
} AppDiagSnapshot_t;

/* Inicializace modulu (vytvoření mutexu) - volat před startem vláken */
void AppDiag_Init(void);

/* Zápisové funkce pro inicializaci a běh */
void AppDiag_SetThreadIds(const AppThreads_t *threads);
void AppDiag_SetInitResult(int32_t lwip_status, int32_t srv_err, int32_t rx_err);

/* Bezpečné získání konzistentní kopie a serializace do 37B UDP paketu */
void AppDiag_GetSnapshot(AppDiagSnapshot_t *out_snap);
void AppDiag_SerializePacket37B(uint8_t *out_buf);

/* Volat periodicky 1x za 500–1000 ms (např. ze StartDefaultTask) */
uint8_t AppDiag_UpdateCpuLoad(void);

#endif /* APP_DIAG_H */

