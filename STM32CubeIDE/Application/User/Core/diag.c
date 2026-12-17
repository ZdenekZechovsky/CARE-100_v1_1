/*
 * diag.c
 *
 *  Created on: 19. 11. 2026
 *      Author: zdenek.zechovsky
 */
#include "lwip/opt.h"
#include "lwip/arch.h"
#include "lwip/api.h"
#include "lwip/ip_addr.h"
#include "lwip/stats.h"
#include "lwip/memp.h"
#include "cmsis_os.h"
#include <string.h>
#include "main.h"
#include "app_diag.h"

#define UDP_SERVER_PORT     1159
#define EXPECTED_RX_LEN     4
#define HEADER_BYTE         0xDD
#define CMD_REPLY_37B       0x11
#define CMD_REPLY_210B      0x22

/* Volitelná funkce z ethernetif.c (USER CODE BEGIN 8).
 * Díky atributu 'weak' půjde projekt přeložit i bez úpravy ethernetif.c (hodnoty budou 0). */
__attribute__((weak)) void EthIf_GetRxPoolStats(uint16_t *used, uint16_t *max, uint16_t *err, uint8_t *alloc_err_flag)
{
    if (used) *used = 0;
    if (max)  *max  = 0;
    if (err)  *err  = 0;
    if (alloc_err_flag) *alloc_err_flag = 0;
}

/* Pomocné funkce pro zápis Big-Endian hodnot do bajtového pole */
static inline void put_u32_be(uint8_t *buf, uint32_t val) {
    buf[0] = (uint8_t)(val >> 24);
    buf[1] = (uint8_t)(val >> 16);
    buf[2] = (uint8_t)(val >> 8);
    buf[3] = (uint8_t)(val);
}

static inline void put_u16_be(uint8_t *buf, uint16_t val) {
    buf[0] = (uint8_t)(val >> 8);
    buf[1] = (uint8_t)(val);
}

/* Bezpečné vyčtení jednoho LwIP MEMP poolu (used, max, err) */
static inline void serialize_memp_pool(uint8_t *buf, int pool_idx)
{
#if LWIP_STATS && MEMP_STATS
    if (lwip_stats.memp[pool_idx] != NULL)
    {
        put_u32_be(&buf[0], (uint32_t)lwip_stats.memp[pool_idx]->used);
        put_u32_be(&buf[4], (uint32_t)lwip_stats.memp[pool_idx]->max);
        put_u32_be(&buf[8], (uint32_t)lwip_stats.memp[pool_idx]->err);
        return;
    }
#else
    (void)pool_idx;
#endif
    memset(buf, 0, 12);
}

void AppDiag_SerializePacket37B(uint8_t *out_buf)
{
    AppDiagSnapshot_t snap;
    AppDiag_GetSnapshot(&snap);

    /* Od payload[37] zbývá do konce 210B paketu 173 bajtů (využijeme 112 B) */
    memset(out_buf, 0, 116);

    /* --- 1. RTOS Uptime, Heap a volné Stacky vláken (offset 0..43) --- */
    put_u32_be(&out_buf[0],  snap.uptime_ms);                     /* payload[37..40]: Uptime [ms] */
    put_u32_be(&out_buf[4],  snap.free_heap_bytes);               /* payload[41..44]: Volný FreeRTOS heap [B] */
    put_u32_be(&out_buf[8],  snap.min_free_heap_bytes);           /* payload[45..48]: Min. volný FreeRTOS heap [B] */
    put_u32_be(&out_buf[12], snap.stack_free_udp_srv);            /* payload[49..52]: Volný stack UdpDiag1159 */
    put_u32_be(&out_buf[16], snap.stack_free_udp_AudioData_rx);   /* payload[53..56]: Volný stack UdpAudio1171 */
    put_u32_be(&out_buf[20], snap.stack_free_udp_VideoData_rx);   /* payload[57..60]: Volný stack UdpVideo1070 */
    put_u32_be(&out_buf[24], snap.stack_free_udp_FlightData_rx);  /* payload[61..64]: Volný stack UdpFlight1170 */
    put_u32_be(&out_buf[28], snap.stack_free_spi_FlightData);     /* payload[65..68]: Volný stack SpiFlightTx */
    put_u32_be(&out_buf[32], snap.stack_free_eth_if);             /* payload[69..72]: Volný stack EthIf */
    put_u32_be(&out_buf[36], snap.stack_free_eth_link);           /* payload[73..76]: Volný stack EthLink */
    put_u32_be(&out_buf[40], snap.stack_free_tcpip);              /* payload[77..80]: Volný stack TCP/IP */

    /* --- 2. LwIP TX RAM Heap - MEM_SIZE (offset 44..55) --- */
#if LWIP_STATS && MEM_STATS
    uint32_t lwip_heap_avail = (uint32_t)lwip_stats.mem.avail;
    uint32_t lwip_heap_used  = (uint32_t)lwip_stats.mem.used;
    uint32_t lwip_heap_free  = (lwip_heap_avail >= lwip_heap_used) ? (lwip_heap_avail - lwip_heap_used) : 0U;

    put_u32_be(&out_buf[44], lwip_heap_free);                     /* payload[81..84]: Volný LwIP heap [B] */
    put_u32_be(&out_buf[48], (uint32_t)lwip_stats.mem.max);       /* payload[85..88]: Max. obsazený LwIP heap [B] */
    put_u32_be(&out_buf[52], (uint32_t)lwip_stats.mem.err);       /* payload[89..92]: Počet chyb alokace LwIP heapu */
#endif

    /* --- 3. LwIP Memory Pooly: used, max, err (offset 56..91) --- */
    /* MEMP_PBUF (používá ho každé netbuf_ref pro UDP ACK, payload[93..96]=used, [97..100]=max, [101..104]=err ) */
    serialize_memp_pool(&out_buf[56], MEMP_PBUF);

    /* TCPIP_MSG_INPKT (fronta příchozích paketů): payload[105..108]=used, [109..112]=max, [113..116]=err */
    serialize_memp_pool(&out_buf[68], MEMP_TCPIP_MSG_INPKT);

    /* NETBUF (UDP/TCP netbufy): payload[117..120]=used, [121..124]=max, [125..128]=err */
    serialize_memp_pool(&out_buf[80], MEMP_NETBUF);

    /* --- 4. Ethernet DMA Zero-Copy RX_POOL z ethernetif.c (offset 92..107) --- */
    uint16_t rx_used = 0, rx_max = 0, rx_err = 0;
    uint8_t  rx_alloc_err_flag = 0;
    EthIf_GetRxPoolStats(&rx_used, &rx_max, &rx_err, &rx_alloc_err_flag);

    put_u32_be(&out_buf[92],  (uint32_t)rx_used);                 /* payload[129..132]: Aktuálně obsazené DMA RX buffery */
    put_u32_be(&out_buf[96],  (uint32_t)rx_max);                  /* payload[133..136]: Max. obsazené DMA RX buffery */
    put_u32_be(&out_buf[100], (uint32_t)rx_err);                  /* payload[137..140]: Počet selhání alokace RX_POOL */
    put_u32_be(&out_buf[104], (uint32_t)rx_alloc_err_flag);       /* payload[141..144]: Stav RxAllocStatus (1 = RX_ALLOC_ERROR) */

    /* --- 5. Počet chyb v NETCONN poolu (offset 108..111) --- */
#if LWIP_STATS && MEMP_STATS

    if (lwip_stats.memp[MEMP_NETCONN] != NULL)
    {
        put_u32_be(&out_buf[108], (uint32_t)lwip_stats.memp[MEMP_NETCONN]->err); /* payload[145..148]: Chyby MEMP_NETCONN */
    }
#endif

    /* --- 6. Okamžitý CPU Load v % (offset 112..115) --- */
    put_u32_be(&out_buf[112], (uint32_t)snap.cpu_load_percent);
}

void UdpServerTask(void *argument)
{
    struct netconn *conn;
    struct netbuf *rx_buf;
    err_t err;
    static uint8_t counter = 0;

    /* Vytvoření nového UDP spojení */
    conn = netconn_new(NETCONN_UDP);
    if (conn == NULL)
    {
        osThreadExit();
        return;
    }

    /* Navázání na port 1159 pro všechna síťová rozhraní */
    err = netconn_bind(conn, IP_ADDR_ANY, UDP_SERVER_PORT);
    if (err != ERR_OK)
    {
        netconn_delete(conn);
        osThreadExit();
        return;
    }

    while (1)
    {
        /* Blokující čekání na příchozí UDP paket */
        err = netconn_recv(conn, &rx_buf);
        if (err == ERR_OK && rx_buf != NULL)
        {
            void *data = NULL;
            u16_t len = 0;

            HAL_GPIO_TogglePin(GPIOC, GPIO_PIN_2);

            /* Získání ukazatele na data a jejich délky */
            if (netbuf_data(rx_buf, &data, &len) == ERR_OK)
            {
                uint8_t *payload = (uint8_t *)data;

                /* Kontrola délky 4 B a prvního bytu 0xDD */
                if (len == EXPECTED_RX_LEN && payload[0] == HEADER_BYTE)
                {
                    u16_t tx_len = 0;

                    if (payload[1] == CMD_REPLY_37B)
                    {
                        tx_len = 37;
                    }
                    else if (payload[1] == CMD_REPLY_210B)
                    {
                        tx_len = 210;
                    }

                    if (tx_len > 0)
                    {
                        /* Uložení zdrojové IP adresy a portu odesílatele */
                        ip_addr_t dest_ip = *netbuf_fromaddr(rx_buf);
                        u16_t dest_port = netbuf_fromport(rx_buf);

                        /* Alokace a odeslání odpovědi */
                        struct netbuf *tx_buf = netbuf_new();
                        if (tx_buf != NULL)
                        {
                            void *tx_data = netbuf_alloc(tx_buf, tx_len);
                            if (tx_data != NULL)
                            {
                                uint8_t *tx_payload = (uint8_t *)tx_data;
                                /* Vyplnění nulami */
                                memset(tx_data, 0, tx_len);
                                tx_payload[0] = HEADER_BYTE;
                                tx_payload[1] = counter++;
                                tx_payload[17] = 25;
                                memcpy(&tx_payload[19], "CARE-100 v1.1   ", 16);

                                if (tx_len == 210)
                                {
                                    AppDiag_SerializePacket37B(&tx_payload[37]);
                                }

                                /* Odeslání zpět na IP a port, odkud dotaz přišel */
                                netconn_sendto(conn, tx_buf, &dest_ip, dest_port);
                            }
                            /* Uvolnění odchozího netbufu */
                            netbuf_delete(tx_buf);
                        }
                    }
                }
            }

            /* NUTNÉ: Uvolnění příchozího netbufu, jinak se vyčerpá PBUF pool */
            netbuf_delete(rx_buf);
        }
    }
}
