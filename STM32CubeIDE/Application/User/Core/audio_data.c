/*
 * audio_data.c
 *
 *  Created on: 19. 11. 2026
 *      Author: zdenek.zechovsky
 */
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

#define UDP_DATA_PORT       1171
#define PKT_HEADER_BYTE     0xA1
#define RX_HEADER_LEN       7       /* 1B hlavička + 4B ID + 2B délka dat */
#define TX_ACK_LEN          5       /* 1B hlavička + 4B ID */

#define PTS_PORT    1040
#define PTS_SRC_IP_ADDR "129.200.99.80"     //!< IPv4 adresa zdroje PTS (pakety z jinych adres neprijme)

typedef struct {
    uint8_t system_hour;
    uint8_t system_min;
    uint8_t system_sec;
    uint8_t gps_hour;
    uint8_t gps_min;
    uint8_t gps_sec;
    uint8_t bcd_year;
    uint8_t bcd_month;
    uint8_t bcd_day;
} FlightTime_t;

void UdpAudioDataRxTask(void *argument)
{
    struct netconn *conn;
    struct netbuf *rx_buf;
    err_t err;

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

                            __attribute__((section(".RAM_D1"), aligned(32))) static FlightTime_t flight_time;
                            const uint8_t flight_time_size = sizeof(FlightTime_t);
                            static uint8_t last_sec = 0xff;

                            /* 2. Přečtení užitečných dat od offsetu RX_HEADER_LEN */
                            if (netbuf_copy_partial(rx_buf, &flight_time, flight_time_size, RX_HEADER_LEN) == flight_time_size)
                            {
                                if (last_sec != flight_time.system_sec)
                                {
                                    last_sec = flight_time.system_sec;

                                    /* NUTNÉ: Propíše celou 32B cache lajnu z D-Cache do fyzické RAM pro Ethernet DMA */
                                    SCB_CleanDCache_by_Addr((uint32_t *)&flight_time, 32);

                                    struct netbuf *tx_buf_pts = netbuf_new();
                                    if (tx_buf_pts != NULL)
                                    {
                                        if (netbuf_ref(tx_buf_pts, &flight_time, flight_time_size) == ERR_OK)
                                        {
                                            ip_addr_t pts_ip;
                                            IP_ADDR4(&pts_ip, 129, 200, 99, 255);

                                            err_t send_err = netconn_sendto(conn, tx_buf_pts, &pts_ip, PTS_PORT);
                                            if (send_err != ERR_OK)
                                            {
                                                printf("UDP PTS sendto err: %d\r\n", (int)send_err);
                                            }
                                        }
                                        netbuf_delete(tx_buf_pts);
                                    }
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
