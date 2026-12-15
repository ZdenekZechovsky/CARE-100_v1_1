/*
 * spi_thread.h
 *
 *  Created on: 20. 11. 2026
 *      Author: zdenek.zechovsky
 */

#ifndef APPLICATION_INC_SPI_THREAD_H_
#define APPLICATION_INC_SPI_THREAD_H_

#define BUFFER_NUM		4
#define MAX_SPI_PAYLOAD 1024

typedef struct {
    uint16_t length;
    uint8_t *buff;
} SpiMessage_t;

void SpiSenderThread(void *argument);

#endif /* APPLICATION_INC_SPI_THREAD_H_ */
