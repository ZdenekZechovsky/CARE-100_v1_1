/*
 * flight_data.c
 *
 *  Created on: 19. 11. 2026
 *      Author: zdenek.zechovsky
 */
#include "lwip/opt.h"
#include "lwip/arch.h"
#include "lwip/api.h"
#include "lwip/ip_addr.h"
#include "cmsis_os.h"
#include <string.h>
#include "main.h"
#include "spi_thread.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

#define UDP_DATA_PORT       1170
#define PKT_HEADER_BYTE     0xFD
#define RX_HEADER_LEN       7       /* 1B hlavička + 4B ID + 2B délka dat */
#define TX_ACK_LEN          5       /* 1B hlavička + 4B ID */

extern QueueHandle_t udpToSpiQueue;

__attribute__((section(".RAM_D1"), aligned(32))) static uint8_t spiBuffer[MAX_SPI_PAYLOAD * BUFFER_NUM];

void UdpFlightDataRxTask(void *argument)
{
    struct netconn *conn;
    struct netbuf *rx_buf;
    err_t err;
    static uint8_t cnt = 0;

    conn = netconn_new(NETCONN_UDP);
    if (conn == NULL)
    {
        osThreadExit();
        return;
    }

    err = netconn_bind(conn, IP_ADDR_ANY, UDP_DATA_PORT);
    if (err != ERR_OK)
    {
        netconn_delete(conn);
        osThreadExit();
        return;
    }

    while (1)
    {
        err = netconn_recv(conn, &rx_buf);
        if (err == ERR_OK && rx_buf != NULL)
        {
            u16_t total_len = netbuf_len(rx_buf);

            /* Paket musí mít minimálně 7 B (kompletní hlavička) */
            if (total_len >= RX_HEADER_LEN)
            {
                uint8_t header[RX_HEADER_LEN];

                /* Přečtení 7B hlavičky (funguje i při zřetězení více pbufů) */
                if (netbuf_copy_partial(rx_buf, header, RX_HEADER_LEN, 0) == RX_HEADER_LEN)
                {
                    /* 1. pozice (index 0): kontrola 0xFD */
                    if (header[0] == PKT_HEADER_BYTE)
                    {
                        /* 2.–5. pozice (index 1–4): 32bit ID paketu (Big-Endian, MSB na 2. pozici) */
                        uint32_t packet_id = ((uint32_t)header[1] << 24) |
                                             ((uint32_t)header[2] << 16) |
                                             ((uint32_t)header[3] << 8)  |
                                             ((uint32_t)header[4]);

                        /* 6.–7. pozice (index 5–6): 16bit velikost dat (Big-Endian, MSB na 6. pozici) */
                        uint16_t data_len = ((uint16_t)header[5] << 8) |
                                            ((uint16_t)header[6]);

                        /* Ověření, že délka přijatého paketu přesně sedí na hlavičku + blok dat */
                        if (total_len == (RX_HEADER_LEN + data_len))
                        {
                            /*
                             * TODO: Zpracování datového bloku od 8. pozice (offset 7, délka data_len)
                             * Příklad zkopírování dat do vlastního bufferu:
                             * if (data_len <= sizeof(my_rx_buffer)) {
                             *     netbuf_copy_partial(rx_buf, my_rx_buffer, data_len, RX_HEADER_LEN);
                             * }
                             */

                            ip_addr_t dest_ip = *netbuf_fromaddr(rx_buf);
                            u16_t dest_port = netbuf_fromport(rx_buf);

                            /* Vlastní statický buffer pro konkrétní UDP server (nezdílet mezi tasky 1170 a 1171) */
                            __attribute__((section(".RAM_D1"), aligned(32))) static uint8_t ack_data[32];
                            ack_data[0] = PKT_HEADER_BYTE;
                            ack_data[1] = (uint8_t)((packet_id >> 24) & 0xFF); /* MSB */
                            ack_data[2] = (uint8_t)((packet_id >> 16) & 0xFF);
                            ack_data[3] = (uint8_t)((packet_id >> 8)  & 0xFF);
                            ack_data[4] = (uint8_t)(packet_id & 0xFF); 		/* LSB */

                            /* Propíše 32B cache lajnu z D-Cache do fyzické RAM pro Ethernet DMA */
                            SCB_CleanDCache_by_Addr((uint32_t *)ack_data, 32);

                            /* Alokace a odeslání 5B potvrzení */
                            struct netbuf *tx_buf = netbuf_new();
                            if (tx_buf != NULL)
                            {
                            	if (netbuf_ref(tx_buf, ack_data, TX_ACK_LEN) == ERR_OK)
                            	{
                            		err_t send_err = netconn_sendto(conn, tx_buf, &dest_ip, dest_port);
                            		if (send_err != ERR_OK)
                            		{
                            			printf("UDP 1170 sendto err: %d\r\n", (int)send_err);
                            		}
                            	}
                            	netbuf_delete(tx_buf);
                            }

                            /* Kontrola, že za hlavičkou jsou data a vejdou se do bufferu pro SPI */
                            if (data_len > 0 && data_len <= MAX_SPI_PAYLOAD)
                            {
                            	SpiMessage_t msg;
                            	msg.buff = spiBuffer + cnt * MAX_SPI_PAYLOAD;
                            	msg.length = data_len;
                            	cnt = (cnt + 1) & (BUFFER_NUM - 1);

                            	/* 2. Přečtení užitečných dat od offsetu RX_HEADER_LEN */
                            	if (netbuf_copy_partial(rx_buf, msg.buff, data_len, RX_HEADER_LEN) == data_len)
                            	{
                            		/* Zde vyhodnoťte obsah 'header' a odešlete payload do SPI vlákna */
                            		xQueueSend(udpToSpiQueue, &msg, 0);
                            	}

                            }
                        }
                    }
                }
            }

            netbuf_delete(rx_buf);
        }
    }
}



