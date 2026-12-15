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

#define UDP_DATA_PORT       1070

void UdpVideoDataRxTask(void *argument)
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
            netbuf_delete(rx_buf);
        }
    }
}
