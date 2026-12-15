#include "app_init.h"
#include "main.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"

/* Hlavičky vašich modulů */
#include "app_diag.h"
#include "diag.h"
#include "flight_data.h"
#include "audio_data.h"
#include "spi_thread.h"

/* Hlavičky FTP serveru */
#include "ftp_virtual_fs.h"
#include "ftp_server.h"

/* Hlavičky SPI vlákna */
#include "semphr.h"

/* Prototyp z video_data.c (pokud ještě nemáte video_data.h) */
extern void UdpVideoDataRxTask(void *argument);

/*
 * Fronta mezi UdpFlightDataRxTask a SpiSenderThread.
 * POZNÁMKA: Pokud už máte 'QueueHandle_t udpToSpiQueue;' definovanou v spi_thread.c,
 * změňte zde deklaraci na 'extern QueueHandle_t udpToSpiQueue;'.
 */
QueueHandle_t udpToSpiQueue = NULL;
SemaphoreHandle_t spiTxDoneSem = NULL;

/* Atributy jednotlivých vláken (stack_size je v CMSIS-RTOS v2 v bajtech!) */
static const osThreadAttr_t spiFlightTask_attr = {
    .name       = "SpiFlightTx",
    .stack_size = 2048,
    .priority   = (osPriority_t) osPriorityAboveNormal, /* Vyšší priorita pro rychlé vyprazdňování ring bufferu */
};

static const osThreadAttr_t udpFlightTask_attr = {
    .name       = "UdpFlight1170",
    .stack_size = 2048,
    .priority   = (osPriority_t) osPriorityAboveNormal,
};

static const osThreadAttr_t udpAudioTask_attr = {
    .name       = "UdpAudio1171",
    .stack_size = 2048,
    .priority   = (osPriority_t) osPriorityNormal,
};

static const osThreadAttr_t udpVideoTask_attr = {
    .name       = "UdpVideo1070",
    .stack_size = 2048,
    .priority   = (osPriority_t) osPriorityNormal,
};

static const osThreadAttr_t udpDiagTask_attr = {
    .name       = "UdpDiag1159",
    .stack_size = 2048,
    .priority   = (osPriority_t) osPriorityBelowNormal,
};

void App_PreLwip_Init(void)
{
    /* 1. Vytvoření mutexu diagnostiky, fronty a semaforu ještě PŘED zapnutím ETH DMA */
    AppDiag_Init();

    udpToSpiQueue = xQueueCreate(BUFFER_NUM, sizeof(SpiMessage_t));
    spiTxDoneSem  = xSemaphoreCreateBinary();
    if (udpToSpiQueue == NULL || spiTxDoneSem == NULL)
    {
        Error_Handler();
    }
}

void App_PostLwip_Init(void)
{
    AppThreads_t app_threads = {0};

    /* LwIP tcpip_thread (priorita 40 = osPriorityHigh) už běží, okamžitě navážeme UDP porty */
    app_threads.spi_FlightData_task    = osThreadNew(SpiSenderThread,     NULL, &spiFlightTask_attr);
    app_threads.udp_FlightData_rx_task = osThreadNew(UdpFlightDataRxTask, NULL, &udpFlightTask_attr);
    app_threads.udp_AudioData_rx_task  = osThreadNew(UdpAudioDataRxTask,  NULL, &udpAudioTask_attr);
    app_threads.udp_VideoData_rx_task  = osThreadNew(UdpVideoDataRxTask,  NULL, &udpVideoTask_attr);
    app_threads.udp_server_task        = osThreadNew(UdpServerTask,       NULL, &udpDiagTask_attr);

    if (app_threads.spi_FlightData_task    == NULL ||
        app_threads.udp_FlightData_rx_task == NULL ||
        app_threads.udp_AudioData_rx_task  == NULL ||
        app_threads.udp_VideoData_rx_task  == NULL ||
        app_threads.udp_server_task        == NULL)
    {
        Error_Handler();
    }

    app_threads.eth_if_task   = (osThreadId_t)xTaskGetHandle("EthIf");
    app_threads.eth_link_task = (osThreadId_t)xTaskGetHandle("EthLink");
    app_threads.tcpip_task    = (osThreadId_t)xTaskGetHandle("tcpip_thread");
    if (app_threads.tcpip_task == NULL) {
        /* Pokud je předefinováno TCPIP_THREAD_NAME jako ve starém projektu: */
        app_threads.tcpip_task = (osThreadId_t)xTaskGetHandle("TCP/IP");
    }

    AppDiag_SetThreadIds(&app_threads);

    /* 2. Naplnění 24 KB virtuálních souborů (rand/sprintf) PŘED startem síťového provozu */
    init_file_system();
	ftp_set_username("Speel_Care_01_2006");
	ftp_set_password("PepaSzeSpEelU");

    /* Spuštění FTP serveru */
    ftp_init();
    ftp_start();
}

