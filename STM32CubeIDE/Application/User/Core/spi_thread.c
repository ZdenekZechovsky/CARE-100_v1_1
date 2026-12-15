/*
 * spi_thread.c
 *
 *  Created on: 20. 11. 2026
 *      Author: zdenek.zechovsky
 */

#include "cmsis_os.h"
#include <string.h>
#include "main.h"
#include "spi_thread.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

extern SPI_HandleTypeDef hspi5;
extern DMA_HandleTypeDef hdma_spi5_tx;

extern QueueHandle_t udpToSpiQueue;
extern SemaphoreHandle_t spiTxDoneSem;

// Buffer pro DMA zarovnaný na 32 bytů (nesmí být v DTCM RAM!)
// Pokud máte v linker skriptu sekci pro D2/AXI SRAM (např. .RAM_D2 nebo .dma_buffer),
// odkomentujte atribut sekce níže:
// __attribute__((section(".RAM_D2")))
__attribute__((section(".RAM_D1"), aligned(32))) static uint8_t spiTxDmaBuffer[MAX_SPI_PAYLOAD];

// Callback zavolaný po odvysílání všech dat včetně HW CRC bytu
void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi->Instance == SPI5)
    {
        BaseType_t xHigherPriorityTaskWoken = pdFALSE;
        xSemaphoreGiveFromISR(spiTxDoneSem, &xHigherPriorityTaskWoken);
        portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
    }
}

// Callback pro případ chyby DMA/SPI, aby vlákno nezůstalo zablokované
void HAL_SPI_ErrorCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi->Instance == SPI5)
    {
        BaseType_t xHigherPriorityTaskWoken = pdFALSE;
        xSemaphoreGiveFromISR(spiTxDoneSem, &xHigherPriorityTaskWoken);
        portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
    }
}

void SpiSenderThread(void *argument)
{
    SpiMessage_t msg;

    while (1)
    {
        if (xQueueReceive(udpToSpiQueue, &msg, portMAX_DELAY) == pdTRUE)
        {
            if (msg.length == 0 || msg.length > MAX_SPI_PAYLOAD || msg.buff == NULL)
            {
                continue;
            }

            /* 1. Přesun dat do zarovnaného lokálního DMA bufferu */
            memcpy(spiTxDmaBuffer, msg.buff, msg.length);

            /* 2. Vyčištění D-Cache (adresa i délka zarovnané na 32 B) */
            uint32_t alignedLen = (msg.length + 31U) & ~31U;
            SCB_CleanDCache_by_Addr((uint32_t *)spiTxDmaBuffer, alignedLen);

            /* Vynulování případného starého signálu semaforu před novou transakcí */
            xSemaphoreTake(spiTxDoneSem, 0);

            /* 3. Aktivace Chip Select (PF6 -> LOW) */
            HAL_GPIO_WritePin(GPIOF, GPIO_PIN_6, GPIO_PIN_RESET);

            /* 4. Start neblokujícího DMA přenosu (STM32H7 připojí HW CRC na konec) */
            if (HAL_SPI_Transmit_DMA(&hspi5, spiTxDmaBuffer, msg.length) == HAL_OK)
            {
                /* Čekání na dokončení (EOT + CRC) s bezpečnostním timeoutem 50 ms */
                if (xSemaphoreTake(spiTxDoneSem, pdMS_TO_TICKS(50)) != pdTRUE)
                {
                    /* Timeout DMA/SPI - nouzové ukončení, aby se SPI handle nezasekl v BUSY */
                    HAL_SPI_Abort(&hspi5);
                }
            }

            /* 5. Deaktivace Chip Select (PF6 -> HIGH) až po EOT */
            HAL_GPIO_WritePin(GPIOF, GPIO_PIN_6, GPIO_PIN_SET);
        }
    }
}

