/*
 * FTP Server for STM32H735 (FreeRTOS + LwIP Netconn API)
 * Original work Copyright (C) 2015 Jean-Michel Gallego
 * Refactored and hardened for STM32H7, Virtual FS, and FatFS.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "ftp_server.h"

#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include "lwip/api.h"
#include "lwip/ip.h"
#include "lwip/tcp.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include "event_groups.h"

#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>

#if !defined(UNUSED)
#define UNUSED(x) ((void)(x))
#endif

#define FTP_VERSION                 "2026-12-14"
#define FTP_PARAM_SIZE              (_MAX_LFN + 16)
#define FTP_CWD_SIZE                (_MAX_LFN + 16)
#define FTP_CMD_SIZE                12
#define FTP_LINE_SIZE               (FTP_CMD_SIZE + FTP_PARAM_SIZE + 4)
#define FTP_DATE_STRING_SIZE        32

#define DEBUG_PRINT(ftp, ...)       do { FTP_LOG_PRINT("[%d] ", (int)((ftp)->ftp_con_num)); FTP_LOG_PRINT(__VA_ARGS__); } while (0)
#define FTP_USER_NAME_OK(name)      (strcmp((name), ftp_user_name) == 0)
#define FTP_USER_PASS_OK(pass)      (strcmp((pass), ftp_user_pass) == 0)
#define FTP_IS_LOGGED_IN(p_ftp)     ((p_ftp)->user == FTP_USER_USER_LOGGED_IN)

#define FTP_BUF_SIZE_MIN            1024U
#define FTP_BUF_SIZE                (FTP_BUF_SIZE_MIN * (FTP_BUF_SIZE_MULT))

#if ((FTP_BUF_SIZE % 32U) != 0U)
#error "FTP_BUF_SIZE must be a multiple of 32 bytes for STM32H7 Cortex-M7 D-Cache alignment."
#endif

#if defined(__GNUC__)
#ifndef ALIGN_32BYTES
  #define ALIGN_32BYTES(buf)        buf __attribute__((aligned(32)))
#endif
#elif defined(__ICCARM__)
  #define ALIGN_32BYTES(buf)        _Pragma("data_alignment=32") buf
#elif defined(__CC_ARM)
  #define ALIGN_32BYTES(buf)        __align(32) buf
#else
  #define ALIGN_32BYTES(buf)        buf
#endif

/**
 * @brief Internal FTP operation result codes.
 */
typedef enum {
    FTP_RES_OK = 0,
    FTP_RES_TIMEOUT,
    FTP_RES_SYNTAX_ERR,
    FTP_RES_ERROR
} ftp_result_t;

/**
 * @brief Data connection establishment mode.
 */
typedef enum {
    DCM_NOT_SET = 0,
    DCM_PASSIVE,
    DCM_ACTIVE
} dcm_type_t;

/**
 * @brief Client authentication state.
 */
typedef enum {
    FTP_USER_NONE = 0,
    FTP_USER_USER_NO_PASS,
    FTP_USER_USER_LOGGED_IN
} ftp_user_t;

/**
 * @brief Per-client FTP session context.
 * Placed in static RAM (.RAM_D1 on STM32H7) to keep stacks small and buffers DMA-aligned.
 */
typedef struct {
    /* Control and data connection handles */
    struct netconn *listdataconn;
    struct netconn *dataconn;
    struct netconn *ctrlconn;
    struct netbuf  *inbuf;
    uint16_t        inbuf_offset;

    /* IPv4 endpoints */
    ip4_addr_t      ipclient;
    ip4_addr_t      ipserver;

    /* Passive/active data port tracking */
    uint16_t        data_port;
    uint16_t        data_port_incremented;

    /* Restart offset set by REST command for subsequent RETR */
    uint32_t        rest_offset;

    /* File system objects */
    FIL             file;
    FILINFO         finfo;

    /* Command and path buffers */
    char            line_buff[FTP_LINE_SIZE];
    char            command[FTP_CMD_SIZE];
    char            parameters[FTP_PARAM_SIZE];
    char            path_rename[FTP_CWD_SIZE];
    char            path[FTP_CWD_SIZE];

    /* 32-byte aligned I/O transfer buffer for DMA and D-Cache safety */
    ALIGN_32BYTES(char ftp_buff[FTP_BUF_SIZE]);

    /* Formatted timestamp scratch buffer */
    char            date_str[FTP_DATE_STRING_SIZE];

    /* Session state */
    uint8_t         ftp_con_num;
    ftp_user_t      user;
    dcm_type_t      data_conn_mode;
} ftp_data_t;

/**
 * @brief FTP command dispatch table entry.
 */
typedef struct {
    const char *cmd;
    ftp_result_t (*func)(ftp_data_t *ftp);
    bool requires_auth;
} ftp_cmd_t;

/**
 * @brief Worker task slot representing one concurrent FTP client connection.
 */
typedef struct {
    uint8_t         number;
    struct netconn *ftp_connection;
    TaskHandle_t    task_handle;
#if FTP_CLIENT_TASK_STATIC == 1
    StackType_t     task_stack[FTP_CLIENT_TASK_STACK_SIZE];
    StaticTask_t    task_static;
#endif
    ftp_data_t      ftp_data;
    volatile bool   busy;
    volatile bool   stop;
} server_stru_t;

/**
 * @brief Global FTP server controller context.
 */
typedef struct {
    TaskHandle_t        server_task_handle;
    SemaphoreHandle_t   stats_mutex;
    volatile ftp_status_t status;
    ftp_stats_t         stats;
    uint16_t            port;
    uint32_t            errors;
    bool                inited;
} ftp_t;

static char ftp_user_name[FTP_USER_NAME_LEN + 1] = FTP_USER_NAME_DEFAULT;
static char ftp_user_pass[FTP_USER_PASS_LEN + 1] = FTP_USER_PASS_DEFAULT;
static ftp_t FTP = { 0 };
static const char *no_conn_allowed = "421 No more connections allowed\r\n";

FTP_STRUCT_MEM_SECTION static server_stru_t ftp_links[FTP_NBR_CLIENTS];

/* ============================================================================
 * Portable String Helpers (ISO C11 / C99 compatible without POSIX extensions)
 * ============================================================================ */

static int ftp_strcasecmp(const char *s1, const char *s2) {
    while (*s1 != '\0' && *s2 != '\0') {
        int c1 = tolower((unsigned char)*s1);
        int c2 = tolower((unsigned char)*s2);
        if (c1 != c2) {
            return c1 - c2;
        }
        s1++;
        s2++;
    }
    return tolower((unsigned char)*s1) - tolower((unsigned char)*s2);
}

/* ============================================================================
 * Synchronization and Network Write Helpers
 * ============================================================================ */

static void ftp_stats_lock(void) {
    if (xSemaphoreTakeRecursive(FTP.stats_mutex, portMAX_DELAY) != pdTRUE) {
        FTP_CRITICAL_ERROR_HANDLER();
    }
}

static void ftp_stats_unlock(void) {
    if (xSemaphoreGiveRecursive(FTP.stats_mutex) != pdTRUE) {
        FTP_CRITICAL_ERROR_HANDLER();
    }
}

static void ftp_set_error(ftp_error_t error) {
    FTP.status = FTP_ERROR_STOPPING;
    FTP.errors |= (1UL << (uint32_t)error);
}

/**
 * @brief Reliably transmit an entire buffer over a LwIP netconn using partial writes.
 */
static ftp_result_t ftp_netconn_write(struct netconn *conn, const void *dataptr, size_t size) {
    if (conn == NULL || (dataptr == NULL && size > 0U)) {
        return FTP_RES_ERROR;
    }

    const uint8_t *ptr = (const uint8_t *)dataptr;
    size_t remaining = size;
    uint8_t retries = 0U;

    while (remaining > 0U) {
        size_t bytes_written = 0U;
        /* Posílej po menších kusech (max TCP_MSS = 1460 B), aby netconn_write nežádal velký souvislý blok */
        size_t chunk = (remaining > 1460U) ? 1460U : remaining;
        err_t err = netconn_write_partly(conn, ptr, chunk, NETCONN_COPY, &bytes_written);

        if (err == ERR_OK && bytes_written > 0U) {
            ptr += bytes_written;
            remaining -= bytes_written;
            retries = 0U;
            continue;
        }

        if ((err == ERR_MEM || err == ERR_TIMEOUT || err == ERR_WOULDBLOCK) && retries < 20U) {
            retries++;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        FTP_LOG_PRINT("ftp_netconn_write failed: err=%d, written=%u, rem=%u\r\n",
                      (int)err, (unsigned int)bytes_written, (unsigned int)remaining);
        return FTP_RES_ERROR;
    }

    return FTP_RES_OK;
}

/**
 * @brief Format and send an FTP control response line to the connected client.
 */
static ftp_result_t ftp_send(ftp_data_t *ftp, const char *fmt, ...) {
    char ctrl_resp[512];
    va_list args;

    va_start(args, fmt);
    int len = vsnprintf(ctrl_resp, sizeof(ctrl_resp), fmt, args);
    va_end(args);

    if (len < 0) {
        return FTP_RES_ERROR;
    }
    if ((size_t)len >= sizeof(ctrl_resp)) {
        len = (int)(sizeof(ctrl_resp) - 1U);
    }

    DEBUG_PRINT(ftp, "%s", ctrl_resp);
    return ftp_netconn_write(ftp->ctrlconn, ctrl_resp, (size_t)len);
}

/* ============================================================================
 * Date / Time Conversion Helpers (FAT Timestamp <-> FTP Formats)
 * ============================================================================ */

/**
 * @brief Convert FAT date/time bitfields into YYYYMMDDHHMMSS string (RFC 3659).
 */
static char* date_time_to_str(char *str, size_t size, uint16_t date, uint16_t time) {
    uint16_t year  = (uint16_t)(((date & 0xFE00U) >> 9U) + 1980U);
    uint8_t  month = (uint8_t)((date & 0x01E0U) >> 5U);
    uint8_t  day   = (uint8_t)(date & 0x001FU);
    uint8_t  hour  = (uint8_t)((time & 0xF800U) >> 11U);
    uint8_t  min   = (uint8_t)((time & 0x07E0U) >> 5U);
    uint8_t  sec   = (uint8_t)((time & 0x001FU) << 1U);

    if (month < 1U || month > 12U) {
        month = 1U;
    }
    if (day < 1U || day > 31U) {
        day = 1U;
    }

    snprintf(str, size, "%04u%02u%02u%02u%02u%02u",
             (unsigned int)year, (unsigned int)month, (unsigned int)day,
             (unsigned int)hour, (unsigned int)min, (unsigned int)sec);
    return str;
}

/**
 * @brief Parse optional YYYYMMDDHHMMSS prefix from non-standard MDTM set-time arguments.
 * @return Offset to filename (15) if valid timestamp prefix was parsed, 0 otherwise.
 */
static uint8_t date_time_get(const char *parameters, uint16_t *pdate, uint16_t *ptime) {
    if (strlen(parameters) <= 15U || parameters[14] != ' ') {
        return 0U;
    }
    for (uint8_t i = 0U; i < 14U; i++) {
        if (!isdigit((unsigned char)parameters[i])) {
            return 0U;
        }
    }

    char tmp[15];
    memcpy(tmp, parameters, 14U);
    tmp[14] = '\0';

    int sec  = atoi(tmp + 12); tmp[12] = '\0';
    int min  = atoi(tmp + 10); tmp[10] = '\0';
    int hour = atoi(tmp + 8);  tmp[8]  = '\0';
    int day  = atoi(tmp + 6);  tmp[6]  = '\0';
    int mon  = atoi(tmp + 4);  tmp[4]  = '\0';
    int year = atoi(tmp);

    if (year < 1980 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hour > 23 || min > 59 || sec > 59) {
        return 0U;
    }

    *ptime = (uint16_t)(((uint16_t)(hour & 0x1F) << 11U) |
                        ((uint16_t)(min  & 0x3F) << 5U)  |
                        ((uint16_t)(sec >> 1) & 0x1FU));
    *pdate = (uint16_t)(((uint16_t)((year - 1980) & 0x7F) << 9U) |
                        ((uint16_t)(mon & 0x0F) << 5U)           |
                        ((uint16_t)(day & 0x1F)));

    return 15U;
}

/* ============================================================================
 * Control Connection Command Reader & Parser
 * ============================================================================ */

/**
 * @brief Fetch the next incoming netbuf from the control connection with inactivity monitoring.
 */
static ftp_result_t ftp_recv_next_netbuf(ftp_data_t *ftp, volatile bool *stop) {
    if (ftp->inbuf != NULL) {
        return FTP_RES_OK;
    }

    err_t err = ERR_TIMEOUT;
    for (uint32_t i = 0U; i < (uint32_t)FTP_SERVER_INACTIVE_CNT; i++) {
        if (*stop || FTP.status == FTP_ERROR || FTP.status == FTP_ERROR_STOPPING) {
            DEBUG_PRINT(ftp, "Client stop requested\r\n");
            return FTP_RES_ERROR;
        }

        err = netconn_recv(ftp->ctrlconn, &ftp->inbuf);
        if (err == ERR_TIMEOUT) {
            if (!FTP_ETH_IS_LINK_UP()) {
                DEBUG_PRINT(ftp, "Ethernet link down\r\n");
                return FTP_RES_ERROR;
            }
            continue;
        } else if (err == ERR_OK) {
            ftp->inbuf_offset = 0U;
            return FTP_RES_OK;
        } else {
            DEBUG_PRINT(ftp, "Control netconn_recv closed/error: %d\r\n", (int)err);
            return FTP_RES_ERROR;
        }
    }

    DEBUG_PRINT(ftp, "Control connection inactivity timeout\r\n");
    return FTP_RES_TIMEOUT;
}

/**
 * @brief Read and parse one complete CRLF-terminated FTP command line.
 *        Handles chained pbufs, fragmented TCP segments, and pipelined commands.
 */
static ftp_result_t ftp_read_and_parse_command(ftp_data_t *ftp, volatile bool *stop) {
    ftp->command[0] = '\0';
    ftp->parameters[0] = '\0';

    size_t line_len = 0U;
    bool line_overflow = false;
    bool got_newline = false;

    while (!got_newline) {
        ftp_result_t res = ftp_recv_next_netbuf(ftp, stop);
        if (res != FTP_RES_OK) {
            return res;
        }

        char *pbuf_data = NULL;
        uint16_t pbuf_len = 0U;
        netbuf_data(ftp->inbuf, (void **)&pbuf_data, &pbuf_len);

        while (ftp->inbuf_offset < pbuf_len) {
            char c = pbuf_data[ftp->inbuf_offset++];
            if (c == '\n') {
                got_newline = true;
                break;
            }
            if (c == '\r') {
                continue;
            }
            if (line_len < (sizeof(ftp->line_buff) - 1U)) {
                ftp->line_buff[line_len++] = c;
            } else {
                line_overflow = true;
            }
        }

        /* Advance to next chained pbuf or free exhausted netbuf */
        if (ftp->inbuf_offset >= pbuf_len) {
            if (netbuf_next(ftp->inbuf) < 0) {
                netbuf_delete(ftp->inbuf);
                ftp->inbuf = NULL;
            }
            ftp->inbuf_offset = 0U;
        }
    }

    ftp->line_buff[line_len] = '\0';

    if (line_overflow) {
        return FTP_RES_SYNTAX_ERR;
    }

    /* Ignore empty lines */
    if (line_len == 0U) {
        return FTP_RES_OK;
    }

    /* Extract command verb and normalize to uppercase (RFC 959 commands are case-insensitive) */
    size_t pos = 0U;
    size_t cmd_idx = 0U;
    while (pos < line_len && ftp->line_buff[pos] != ' ') {
        if (cmd_idx < (FTP_CMD_SIZE - 1U)) {
            ftp->command[cmd_idx++] = (char)toupper((unsigned char)ftp->line_buff[pos]);
        } else {
            /* Command token too long: mark as invalid verb so dispatcher replies 500 */
            strcpy(ftp->command, "?");
            cmd_idx = 1U;
            while (pos < line_len && ftp->line_buff[pos] != ' ') {
                pos++;
            }
            break;
        }
        pos++;
    }
    ftp->command[cmd_idx] = '\0';

    /* Skip single separator space (and any extra leading spaces before argument) */
    while (pos < line_len && ftp->line_buff[pos] == ' ') {
        pos++;
    }

    /* Copy command parameters */
    if (pos < line_len) {
        size_t param_len = line_len - pos;
        if (param_len >= FTP_PARAM_SIZE) {
            return FTP_RES_SYNTAX_ERR;
        }
        memcpy(ftp->parameters, &ftp->line_buff[pos], param_len);
        ftp->parameters[param_len] = '\0';
    }

    if (strcmp(ftp->command, "PASS") == 0) {
        DEBUG_PRINT(ftp, "Incoming: PASS ****\r\n");
    } else {
        DEBUG_PRINT(ftp, "Incoming: %s %s\r\n", ftp->command, ftp->parameters);
    }

    return FTP_RES_OK;
}

/* ============================================================================
 * Data Connection Management (Passive & Active Modes)
 * ============================================================================ */

static ftp_result_t pasv_con_close(ftp_data_t *ftp) {
    if (ftp->listdataconn != NULL) {
        netconn_close(ftp->listdataconn);
        if (netconn_delete(ftp->listdataconn) != ERR_OK) {
            FTP_LOG_PRINT("Passive listen netconn_delete error\r\n");
        }
        ftp->listdataconn = NULL;
    }
    return FTP_RES_OK;
}

/**
 * @brief Allocate, bind, and listen on a passive TCP port for the current client slot.
 *        Automatically probes the client's port range if a port is still in TCP TIME_WAIT.
 */
static ftp_result_t pasv_con_open(ftp_data_t *ftp) {
    pasv_con_close(ftp);

    uint16_t base_port = (uint16_t)(FTP_DATA_PORT + ((uint16_t)ftp->ftp_con_num * (uint16_t)FTP_PASV_PORT_RANGE));
    err_t err = ERR_USE;

    for (uint16_t attempt = 0U; attempt < (uint16_t)FTP_PASV_PORT_RANGE; attempt++) {
        ftp->data_port_incremented = (uint16_t)((ftp->data_port_incremented + 1U) % (uint16_t)FTP_PASV_PORT_RANGE);
        ftp->data_port = (uint16_t)(base_port + ftp->data_port_incremented);

        ftp->listdataconn = netconn_new(NETCONN_TCP);
        if (ftp->listdataconn == NULL) {
            DEBUG_PRINT(ftp, "Passive netconn_new failed\r\n");
            return FTP_RES_ERROR;
        }

#if defined(SO_REUSE) && (SO_REUSE == 1)
        ip_set_option(ftp->listdataconn->pcb.tcp, SOF_REUSEADDR);
#endif

        err = netconn_bind(ftp->listdataconn, IP_ADDR_ANY, ftp->data_port);
        if (err == ERR_OK) {
            break;
        }

        /* Clean up failed netconn before trying next port in range */
        netconn_delete(ftp->listdataconn);
        ftp->listdataconn = NULL;

        if (err != ERR_USE) {
            DEBUG_PRINT(ftp, "Passive netconn_bind failed with err=%d\r\n", (int)err);
            return FTP_RES_ERROR;
        }
    }

    if (ftp->listdataconn == NULL) {
        DEBUG_PRINT(ftp, "No free passive port available in range\r\n");
        return FTP_RES_ERROR;
    }

    netconn_set_recvtimeout(ftp->listdataconn, FTP_PSV_LISTEN_TIMEOUT_MS);
    err = netconn_listen(ftp->listdataconn);
    if (err != ERR_OK) {
        DEBUG_PRINT(ftp, "Passive netconn_listen failed: %d\r\n", (int)err);
        netconn_delete(ftp->listdataconn);
        ftp->listdataconn = NULL;
        return FTP_RES_ERROR;
    }

    return FTP_RES_OK;
}

static ftp_result_t data_con_open(ftp_data_t *ftp) {
    if (ftp->data_conn_mode == DCM_NOT_SET) {
        DEBUG_PRINT(ftp, "No data connection mode established (PASV/EPSV/PORT required)\r\n");
        return FTP_RES_ERROR;
    }

    DEBUG_PRINT(ftp, "Opening data connection in %s mode\r\n",
                (ftp->data_conn_mode == DCM_PASSIVE) ? "passive" : "active");

    if (ftp->data_conn_mode == DCM_PASSIVE) {
        if (ftp->listdataconn == NULL) {
            return FTP_RES_ERROR;
        }
        netconn_set_recvtimeout(ftp->listdataconn, FTP_PSV_ACCEPT_TIMEOUT_MS);
        if (netconn_accept(ftp->listdataconn, &ftp->dataconn) != ERR_OK) {
            DEBUG_PRINT(ftp, "Passive data netconn_accept timeout/error\r\n");
            return FTP_RES_ERROR;
        }
        /* Listening socket is no longer needed once the data connection is accepted */
        pasv_con_close(ftp);

        netconn_set_recvtimeout(ftp->dataconn, FTP_DATA_IO_TIMEOUT_MS);
        netconn_set_sendtimeout(ftp->dataconn, FTP_DATA_IO_TIMEOUT_MS);
    } else {
        ftp->dataconn = netconn_new(NETCONN_TCP);
        if (ftp->dataconn == NULL) {
            DEBUG_PRINT(ftp, "Active data netconn_new failed\r\n");
            return FTP_RES_ERROR;
        }
        if (netconn_bind(ftp->dataconn, IP_ADDR_ANY, 0U) != ERR_OK) {
            DEBUG_PRINT(ftp, "Active data netconn_bind failed\r\n");
            netconn_delete(ftp->dataconn);
            ftp->dataconn = NULL;
            return FTP_RES_ERROR;
        }

        netconn_set_recvtimeout(ftp->dataconn, FTP_DATA_IO_TIMEOUT_MS);
        netconn_set_sendtimeout(ftp->dataconn, FTP_DATA_IO_TIMEOUT_MS);

        err_t err = netconn_connect(ftp->dataconn, &ftp->ipclient, ftp->data_port);
        if (err != ERR_OK) {
            DEBUG_PRINT(ftp, "Active netconn_connect failed: %d\r\n", (int)err);
            netconn_delete(ftp->dataconn);
            ftp->dataconn = NULL;
            return FTP_RES_ERROR;
        }
    }

    return FTP_RES_OK;
}

static ftp_result_t data_con_close(ftp_data_t *ftp) {
    ftp->data_conn_mode = DCM_NOT_SET;

    if (ftp->dataconn != NULL) {
        /* Half-close TX side and drain any pending RX FIN cleanly */
        netconn_shutdown(ftp->dataconn, 0, 1);
        netconn_set_recvtimeout(ftp->dataconn, 250);

        struct netbuf *tmp_buf = NULL;
        while (netconn_recv(ftp->dataconn, &tmp_buf) == ERR_OK) {
            if (tmp_buf != NULL) {
                netbuf_delete(tmp_buf);
                tmp_buf = NULL;
            }
        }

        netconn_close(ftp->dataconn);
        if (netconn_delete(ftp->dataconn) != ERR_OK) {
            FTP_LOG_PRINT("Data netconn_delete error\r\n");
        }
        ftp->dataconn = NULL;
    }

    return pasv_con_close(ftp);
}

/* ============================================================================
 * Path Manipulation & Permission Helpers
 * ============================================================================ */

/**
 * @brief Move an absolute normalized path one directory level up toward "/".
 */
static void path_up_a_level(char *path) {
    size_t len = strlen(path);
    if (len <= 1U) {
        strcpy(path, "/");
        return;
    }

    if (path[len - 1U] == '/') {
        path[--len] = '\0';
    }

    char *last_slash = strrchr(path, '/');
    if (last_slash == NULL || last_slash == path) {
        strcpy(path, "/");
    } else {
        *last_slash = '\0';
    }
}

/**
 * @brief Build and normalize a canonical path from base_path and client argument.
 *        Safely resolves "." and ".." segments to prevent directory traversal anomalies.
 * @param current_path In/out buffer of size FTP_CWD_SIZE containing current CWD.
 * @param ftp_param    Relative or absolute path parameter received from client.
 * @return true on success, false if resulting path exceeds FTP_CWD_SIZE.
 */
static bool path_build(char *current_path, const char *ftp_param) {
    if (ftp_param == NULL || ftp_param[0] == '\0') {
        return true;
    }

    char combined[FTP_CWD_SIZE];
    int written;

    if (ftp_param[0] == '/') {
        written = snprintf(combined, sizeof(combined), "%s", ftp_param);
    } else {
        size_t cur_len = strlen(current_path);
        const char *sep = (cur_len > 0U && current_path[cur_len - 1U] == '/') ? "" : "/";
        written = snprintf(combined, sizeof(combined), "%s%s%s", current_path, sep, ftp_param);
    }

    if (written < 0 || (size_t)written >= sizeof(combined)) {
        return false;
    }

    char normalized[FTP_CWD_SIZE];
    strcpy(normalized, "/");

    char *cursor = combined;
    while (*cursor != '\0') {
        while (*cursor == '/') {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        char *token = cursor;
        while (*cursor != '\0' && *cursor != '/') {
            cursor++;
        }
        if (*cursor == '/') {
            *cursor++ = '\0';
        }

        if (strcmp(token, ".") == 0) {
            /* Current directory segment: no-op */
        } else if (strcmp(token, "..") == 0) {
            path_up_a_level(normalized);
        } else {
            size_t norm_len = strlen(normalized);
            const char *sep = (normalized[norm_len - 1U] == '/') ? "" : "/";
            int seg_len = snprintf(normalized + norm_len, sizeof(normalized) - norm_len, "%s%s", sep, token);
            if (seg_len < 0 || (size_t)seg_len >= (sizeof(normalized) - norm_len)) {
                return false;
            }
        }
    }

    strncpy(current_path, normalized, FTP_CWD_SIZE);
    current_path[FTP_CWD_SIZE - 1U] = '\0';
    return true;
}

/**
 * @brief Check whether the parent directory of full_path carries the read-only attribute.
 *        Works seamlessly for both physical FatFS and the read-only Virtual FS (including "/").
 */
static bool is_parent_dir_readonly(const char *full_path) {
    char parent[FTP_CWD_SIZE];
    strncpy(parent, full_path, FTP_CWD_SIZE);
    parent[FTP_CWD_SIZE - 1U] = '\0';

    path_up_a_level(parent);

    FILINFO fno;
    if (FTP_F_STAT(parent, &fno) == FR_OK) {
        return (fno.fattrib & AM_RDO) != 0U;
    }
    return false;
}

/**
 * @brief Skip optional leading flags (e.g. "-a", "-la") in LIST/NLST/MLSD parameters.
 */
static const char* skip_list_options(const char *params) {
    if (params == NULL) {
        return "";
    }
    while (*params == ' ') {
        params++;
    }
    while (*params == '-') {
        while (*params != '\0' && *params != ' ') {
            params++;
        }
        while (*params == ' ') {
            params++;
        }
    }
    return params;
}

/* ============================================================================
 * FTP Command Handlers
 * ============================================================================ */

static ftp_result_t ftp_cmd_pwd(ftp_data_t *ftp) {
    return ftp_send(ftp, "257 \"%s\" is your current directory\r\n", ftp->path);
}

static ftp_result_t ftp_cmd_cwd(ftp_data_t *ftp) {
    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No directory name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        return ftp_send(ftp, "500 Command line too long\r\n");
    }

    if (strcmp(target_path, "/") != 0) {
        if (FTP_F_STAT(target_path, &ftp->finfo) != FR_OK || !(ftp->finfo.fattrib & AM_DIR)) {
            return ftp_send(ftp, "550 Failed to change directory to %s\r\n", target_path);
        }
    }

    strncpy(ftp->path, target_path, FTP_CWD_SIZE);
    ftp->path[FTP_CWD_SIZE - 1U] = '\0';
    return ftp_send(ftp, "250 Directory successfully changed.\r\n");
}

static ftp_result_t ftp_cmd_cdup(ftp_data_t *ftp) {
    path_up_a_level(ftp->path);
    return ftp_send(ftp, "250 CDUP command successful.\r\n");
}

static ftp_result_t ftp_cmd_mode(ftp_data_t *ftp) {
    if (ftp_strcasecmp(ftp->parameters, "S") == 0) {
        return ftp_send(ftp, "200 S Ok\r\n");
    }
    return ftp_send(ftp, "504 Only S(tream) mode is supported\r\n");
}

static ftp_result_t ftp_cmd_stru(ftp_data_t *ftp) {
    if (ftp_strcasecmp(ftp->parameters, "F") == 0) {
        return ftp_send(ftp, "200 F Ok\r\n");
    }
    return ftp_send(ftp, "504 Only F(ile) structure is supported\r\n");
}

static ftp_result_t ftp_cmd_type(ftp_data_t *ftp) {
    if (ftp_strcasecmp(ftp->parameters, "A") == 0 || ftp_strcasecmp(ftp->parameters, "A N") == 0) {
        return ftp_send(ftp, "200 TYPE is now ASCII\r\n");
    }
    if (ftp_strcasecmp(ftp->parameters, "I") == 0 || ftp_strcasecmp(ftp->parameters, "L 8") == 0) {
        return ftp_send(ftp, "200 TYPE is now 8-bit binary\r\n");
    }
    return ftp_send(ftp, "504 Unknown TYPE\r\n");
}

static ftp_result_t ftp_cmd_opts(ftp_data_t *ftp) {
    if (ftp_strcasecmp(ftp->parameters, "UTF8 ON") == 0 || ftp_strcasecmp(ftp->parameters, "UTF8") == 0) {
        return ftp_send(ftp, "200 UTF8 mode enabled\r\n");
    }
    return ftp_send(ftp, "501 Option not understood\r\n");
}

static ftp_result_t ftp_cmd_pasv(ftp_data_t *ftp) {
#if FTP_USE_PASSIVE_MODE == 1
    data_con_close(ftp);

    if (pasv_con_open(ftp) == FTP_RES_OK) {
        DEBUG_PRINT(ftp, "Passive data port listening on %u\r\n", (unsigned int)ftp->data_port);
        ftp->data_conn_mode = DCM_PASSIVE;
        return ftp_send(ftp, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u).\r\n",
                        (unsigned int)(ftp->ipserver.addr & 0xFFU),
                        (unsigned int)((ftp->ipserver.addr >> 8U) & 0xFFU),
                        (unsigned int)((ftp->ipserver.addr >> 16U) & 0xFFU),
                        (unsigned int)((ftp->ipserver.addr >> 24U) & 0xFFU),
                        (unsigned int)(ftp->data_port >> 8U),
                        (unsigned int)(ftp->data_port & 0xFFU));
    }

    ftp->data_conn_mode = DCM_NOT_SET;
    return ftp_send(ftp, "425 Can't open passive connection\r\n");
#else
    ftp->data_conn_mode = DCM_NOT_SET;
    return ftp_send(ftp, "421 Passive mode not available\r\n");
#endif
}

static ftp_result_t ftp_cmd_epsv(ftp_data_t *ftp) {
#if FTP_USE_PASSIVE_MODE == 1
    if (ftp->parameters[0] != '\0') {
        if (ftp_strcasecmp(ftp->parameters, "ALL") == 0) {
            return ftp_send(ftp, "200 EPSV ALL ok\r\n");
        }
        if (strcmp(ftp->parameters, "1") != 0) {
            /* Only IPv4 (network protocol 1) is supported (RFC 2428) */
            return ftp_send(ftp, "522 Network protocol not supported, use (1)\r\n");
        }
    }

    data_con_close(ftp);

    if (pasv_con_open(ftp) == FTP_RES_OK) {
        DEBUG_PRINT(ftp, "Extended passive data port listening on %u\r\n", (unsigned int)ftp->data_port);
        ftp->data_conn_mode = DCM_PASSIVE;
        return ftp_send(ftp, "229 Entering Extended Passive Mode (|||%u|)\r\n",
                        (unsigned int)ftp->data_port);
    }

    ftp->data_conn_mode = DCM_NOT_SET;
    return ftp_send(ftp, "425 Can't open passive connection\r\n");
#else
    ftp->data_conn_mode = DCM_NOT_SET;
    return ftp_send(ftp, "421 Passive mode not available\r\n");
#endif
}

static ftp_result_t ftp_cmd_port(ftp_data_t *ftp) {
    data_con_close(ftp);

    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No parameters given\r\n");
    }

    unsigned int vals[6] = { 0 };
    char *p = ftp->parameters;

    for (int i = 0; i < 6; i++) {
        char *endptr = NULL;
        unsigned long v = strtoul(p, &endptr, 10);
        if (endptr == p || v > 255UL) {
            return ftp_send(ftp, "501 Invalid PORT parameters\r\n");
        }
        vals[i] = (unsigned int)v;
        if (i < 5) {
            if (*endptr != ',') {
                return ftp_send(ftp, "501 Invalid PORT parameters\r\n");
            }
            p = endptr + 1;
        } else if (*endptr != '\0') {
            return ftp_send(ftp, "501 Invalid PORT parameters\r\n");
        }
    }

    ip4_addr_t requested_ip;
    IP4_ADDR(&requested_ip, vals[0], vals[1], vals[2], vals[3]);

#if FTP_CHECK_PORT_IP == 1
    ip4_addr_t peer_ip;
    uint16_t dummy_port = 0U;
    if (netconn_peer(ftp->ctrlconn, &peer_ip, &dummy_port) == ERR_OK) {
        if (!ip4_addr_cmp(&requested_ip, &peer_ip)) {
            return ftp_send(ftp, "501 PORT address does not match client IP\r\n");
        }
    }
#endif

    ftp->ipclient = requested_ip;
    ftp->data_port = (uint16_t)((vals[4] << 8U) | vals[5]);
    ftp->data_conn_mode = DCM_ACTIVE;

    DEBUG_PRINT(ftp, "Active data endpoint set to %u.%u.%u.%u:%u\r\n",
                vals[0], vals[1], vals[2], vals[3], (unsigned int)ftp->data_port);

    return ftp_send(ftp, "200 PORT command successful\r\n");
}

static void fat_attrib_to_unix_perms(uint8_t fattrib, char perms[11]) {
    bool is_dir = (fattrib & AM_DIR) != 0U;
    bool is_rdo = (fattrib & AM_RDO) != 0U;

    perms[0]  = is_dir ? 'd' : '-';
    /* Owner */
    perms[1]  = 'r';
    perms[2]  = is_rdo ? '-' : 'w';
    perms[3]  = is_dir ? 'x' : '-';
    /* Group */
    perms[4]  = 'r';
    perms[5]  = '-';
    perms[6]  = is_dir ? 'x' : '-';
    /* Others */
    perms[7]  = 'r';
    perms[8]  = '-';
    perms[9]  = is_dir ? 'x' : '-';
    perms[10] = '\0';
}

static const char* unix_date_str(char *buf, size_t size, uint16_t fdate, uint16_t ftime) {
    static const char *months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    uint8_t mon  = (uint8_t)((fdate >> 5U) & 0x0FU);
    uint8_t day  = (uint8_t)(fdate & 0x1FU);
    uint8_t hour = (uint8_t)((ftime >> 11U) & 0x1FU);
    uint8_t min  = (uint8_t)((ftime >> 5U) & 0x3FU);

    if (mon < 1U || mon > 12U || day == 0U) {
        snprintf(buf, size, "Jan 01 00:00");
    } else {
        snprintf(buf, size, "%s %02u %02u:%02u",
                 months[mon - 1U], (unsigned int)day, (unsigned int)hour, (unsigned int)min);
    }
    return buf;
}

static ftp_result_t ftp_cmd_list(ftp_data_t *ftp) {
    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    const char *path_arg = skip_list_options(ftp->parameters);
    if (path_arg[0] != '\0') {
        if (!path_build(target_path, path_arg)) {
            data_con_close(ftp);
            return ftp_send(ftp, "500 Command line too long\r\n");
        }
    }

    DIR dir;
    if (FTP_F_OPENDIR(&dir, target_path) != FR_OK) {
        data_con_close(ftp);
        return ftp_send(ftp, "550 Can't open directory \"%s\"\r\n", target_path);
    }

    if (data_con_open(ftp) != FTP_RES_OK) {
        FTP_F_CLOSEDIR(&dir);
        data_con_close(ftp);
        return ftp_send(ftp, "425 Can't open data connection\r\n");
    }

    if (ftp_send(ftp, "150 Accepted data connection\r\n") != FTP_RES_OK) {
        FTP_F_CLOSEDIR(&dir);
        data_con_close(ftp);
        return FTP_RES_ERROR;
    }

    bool is_nlst = (strcmp(ftp->command, "NLST") == 0);
    size_t buf_used = 0U;
    char perms[11];
    char entry_line[FTP_CWD_SIZE + 96];

    while (FTP_F_READDIR(&dir, &ftp->finfo) == FR_OK) {
        if (ftp->finfo.fname[0] == '\0') {
            break;
        }
        if (ftp->finfo.fname[0] == '.') {
            continue;
        }

        int line_len;
        if (is_nlst) {
            line_len = snprintf(entry_line, sizeof(entry_line), "%s\r\n", ftp->finfo.fname);
        } else {
            fat_attrib_to_unix_perms(ftp->finfo.fattrib, perms);
            const char *dstr = unix_date_str(ftp->date_str, sizeof(ftp->date_str),
                                             ftp->finfo.fdate, ftp->finfo.ftime);
            unsigned long fsize = (ftp->finfo.fattrib & AM_DIR) ? 0UL : (unsigned long)ftp->finfo.fsize;
            line_len = snprintf(entry_line, sizeof(entry_line), "%s 1 ftp ftp %lu %s %s\r\n",
                                perms, fsize, dstr, ftp->finfo.fname);
        }

        if (line_len <= 0) {
            continue;
        }
        if ((size_t)line_len >= sizeof(entry_line)) {
            line_len = (int)(sizeof(entry_line) - 1U);
        }

        /* Batch directory entries into ftp_buff to minimize small TCP segments */
        if (buf_used + (size_t)line_len > FTP_BUF_SIZE) {
            if (ftp_netconn_write(ftp->dataconn, ftp->ftp_buff, buf_used) != FTP_RES_OK) {
                FTP_F_CLOSEDIR(&dir);
                data_con_close(ftp);
                return ftp_send(ftp, "426 Transfer aborted\r\n");
            }
            buf_used = 0U;
        }

        memcpy(ftp->ftp_buff + buf_used, entry_line, (size_t)line_len);
        buf_used += (size_t)line_len;
    }

    FTP_F_CLOSEDIR(&dir);

    if (buf_used > 0U) {
        if (ftp_netconn_write(ftp->dataconn, ftp->ftp_buff, buf_used) != FTP_RES_OK) {
            data_con_close(ftp);
            return ftp_send(ftp, "426 Transfer aborted\r\n");
        }
    }

    data_con_close(ftp);
    return ftp_send(ftp, "226 Directory send OK.\r\n");
}

static ftp_result_t ftp_cmd_mlsd(ftp_data_t *ftp) {
    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    const char *path_arg = skip_list_options(ftp->parameters);
    if (path_arg[0] != '\0') {
        if (!path_build(target_path, path_arg)) {
            data_con_close(ftp);
            return ftp_send(ftp, "500 Command line too long\r\n");
        }
    }

    DIR dir;
    if (FTP_F_OPENDIR(&dir, target_path) != FR_OK) {
        data_con_close(ftp);
        return ftp_send(ftp, "550 Can't open directory \"%s\"\r\n", target_path);
    }

    if (data_con_open(ftp) != FTP_RES_OK) {
        FTP_F_CLOSEDIR(&dir);
        data_con_close(ftp);
        return ftp_send(ftp, "425 Can't open data connection\r\n");
    }

    if (ftp_send(ftp, "150 Accepted data connection\r\n") != FTP_RES_OK) {
        FTP_F_CLOSEDIR(&dir);
        data_con_close(ftp);
        return FTP_RES_ERROR;
    }

    uint32_t match_count = 0U;
    size_t buf_used = 0U;
    char entry_line[FTP_CWD_SIZE + 96];

    while (FTP_F_READDIR(&dir, &ftp->finfo) == FR_OK) {
        if (ftp->finfo.fname[0] == '\0') {
            break;
        }
        if (ftp->finfo.fname[0] == '.') {
            continue;
        }

        bool is_dir = (ftp->finfo.fattrib & AM_DIR) != 0U;
        bool is_rdo = (ftp->finfo.fattrib & AM_RDO) != 0U;
        const char *perm = is_dir ? (is_rdo ? "el" : "elfpcm") : (is_rdo ? "r" : "radfw");
        const char *type_str = is_dir ? "dir" : "file";
        unsigned long fsize = is_dir ? 0UL : (unsigned long)ftp->finfo.fsize;

        int line_len;
        if (ftp->finfo.fdate != 0U) {
            line_len = snprintf(entry_line, sizeof(entry_line),
                                "Type=%s;Size=%lu;Modify=%s;Perm=%s; %s\r\n",
                                type_str, fsize,
                                date_time_to_str(ftp->date_str, sizeof(ftp->date_str),
                                                 ftp->finfo.fdate, ftp->finfo.ftime),
                                perm, ftp->finfo.fname);
        } else {
            line_len = snprintf(entry_line, sizeof(entry_line),
                                "Type=%s;Size=%lu;Perm=%s; %s\r\n",
                                type_str, fsize, perm, ftp->finfo.fname);
        }

        if (line_len <= 0) {
            continue;
        }
        if ((size_t)line_len >= sizeof(entry_line)) {
            line_len = (int)(sizeof(entry_line) - 1U);
        }

        if (buf_used + (size_t)line_len > FTP_BUF_SIZE) {
            if (ftp_netconn_write(ftp->dataconn, ftp->ftp_buff, buf_used) != FTP_RES_OK) {
                FTP_F_CLOSEDIR(&dir);
                data_con_close(ftp);
                return ftp_send(ftp, "426 Transfer aborted\r\n");
            }
            buf_used = 0U;
        }

        memcpy(ftp->ftp_buff + buf_used, entry_line, (size_t)line_len);
        buf_used += (size_t)line_len;
        match_count++;
    }

    FTP_F_CLOSEDIR(&dir);

    if (buf_used > 0U) {
        if (ftp_netconn_write(ftp->dataconn, ftp->ftp_buff, buf_used) != FTP_RES_OK) {
            data_con_close(ftp);
            return ftp_send(ftp, "426 Transfer aborted\r\n");
        }
    }

    data_con_close(ftp);
    return ftp_send(ftp, "226 Options: -a -l, %lu matches total\r\n", (unsigned long)match_count);
}

static ftp_result_t ftp_cmd_dele(ftp_data_t *ftp) {
    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No file name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        return ftp_send(ftp, "500 Command line too long\r\n");
    }
    if (is_parent_dir_readonly(target_path)) {
        return ftp_send(ftp, "550 Permission denied (directory is read-only)\r\n");
    }
    if (FTP_F_STAT(target_path, &ftp->finfo) != FR_OK) {
        return ftp_send(ftp, "550 File \"%s\" not found\r\n", ftp->parameters);
    }
    if (ftp->finfo.fattrib & AM_DIR) {
        return ftp_send(ftp, "550 \"%s\" is a directory\r\n", ftp->parameters);
    }
    if (ftp->finfo.fattrib & AM_RDO) {
        return ftp_send(ftp, "550 Permission denied (file is read-only)\r\n");
    }
    if (FTP_F_UNLINK(target_path) != FR_OK) {
        return ftp_send(ftp, "450 Can't delete \"%s\"\r\n", ftp->parameters);
    }

    return ftp_send(ftp, "250 Deleted \"%s\"\r\n", ftp->parameters);
}

static ftp_result_t ftp_cmd_noop(ftp_data_t *ftp) {
    return ftp_send(ftp, "200 NOOP ok\r\n");
}

static ftp_result_t ftp_cmd_abor(ftp_data_t *ftp) {
    data_con_close(ftp);
    return ftp_send(ftp, "226 ABOR command successful\r\n");
}

static ftp_result_t ftp_cmd_retr(ftp_data_t *ftp) {
    uint32_t start_offset = ftp->rest_offset;
    ftp->rest_offset = 0U;

    if (ftp->parameters[0] == '\0') {
        data_con_close(ftp);
        return ftp_send(ftp, "501 No file name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        data_con_close(ftp);
        return ftp_send(ftp, "500 Command line too long\r\n");
    }

    if (FTP_F_STAT(target_path, &ftp->finfo) != FR_OK || (ftp->finfo.fattrib & AM_DIR)) {
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_send_failed++;
        ftp_stats_unlock();
        return ftp_send(ftp, "550 File \"%s\" not found\r\n", ftp->parameters);
    }

    if (FTP_F_OPEN(&ftp->file, target_path, FA_READ) != FR_OK) {
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_send_failed++;
        ftp_stats_unlock();
        return ftp_send(ftp, "450 Can't open \"%s\"\r\n", ftp->parameters);
    }

    uint32_t total_size = (uint32_t)FTP_F_SIZE(&ftp->file);
#ifdef FTP_F_LSEEK
    if (start_offset > 0U) {
        if (start_offset > total_size || FTP_F_LSEEK(&ftp->file, start_offset) != FR_OK) {
            FTP_F_CLOSE(&ftp->file);
            data_con_close(ftp);
            ftp_stats_lock();
            FTP.stats.files_send_failed++;
            ftp_stats_unlock();
            return ftp_send(ftp, "550 Invalid restart offset\r\n");
        }
    }
#else
    start_offset = 0U;
#endif

    if (data_con_open(ftp) != FTP_RES_OK) {
        FTP_F_CLOSE(&ftp->file);
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_send_failed++;
        ftp_stats_unlock();
        return ftp_send(ftp, "425 Can't open data connection\r\n");
    }

    uint32_t remaining_to_send = total_size - start_offset;
    DEBUG_PRINT(ftp, "Sending %s (%lu bytes from offset %lu)\r\n",
                target_path, (unsigned long)remaining_to_send, (unsigned long)start_offset);

    if (ftp_send(ftp, "150 Opening binary mode data connection (%lu bytes)\r\n",
                 (unsigned long)remaining_to_send) != FTP_RES_OK) {
        FTP_F_CLOSE(&ftp->file);
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_send_failed++;
        ftp_stats_unlock();
        return FTP_RES_ERROR;
    }

    uint32_t bytes_transferred = 0U;
    while (1) {
        UINT bytes_read = 0U;
        FRESULT fres = FTP_F_READ(&ftp->file, ftp->ftp_buff, FTP_BUF_SIZE, &bytes_read);
        if (fres != FR_OK) {
            DEBUG_PRINT(ftp, "RETR read error %d at %lu bytes\r\n",
                        (int)fres, (unsigned long)bytes_transferred);
            FTP_F_CLOSE(&ftp->file);
            data_con_close(ftp);
            ftp_stats_lock();
            FTP.stats.files_send_failed++;
            ftp_stats_unlock();
            return ftp_send(ftp, "451 Local read error during transfer\r\n");
        }

        if (bytes_read == 0U) {
            break;
        }

        if (ftp_netconn_write(ftp->dataconn, ftp->ftp_buff, (size_t)bytes_read) != FTP_RES_OK) {
            DEBUG_PRINT(ftp, "RETR network write failed at %lu bytes\r\n",
                        (unsigned long)bytes_transferred);
            FTP_F_CLOSE(&ftp->file);
            data_con_close(ftp);
            ftp_stats_lock();
            FTP.stats.files_send_failed++;
            ftp_stats_unlock();
            return ftp_send(ftp, "426 Connection closed; transfer aborted\r\n");
        }

        bytes_transferred += (uint32_t)bytes_read;
    }

    FTP_F_CLOSE(&ftp->file);
    data_con_close(ftp);

    ftp_stats_lock();
    FTP.stats.files_send_successfully++;
    ftp_stats_unlock();

    DEBUG_PRINT(ftp, "Sent %lu bytes\r\n", (unsigned long)bytes_transferred);
    return ftp_send(ftp, "226 File successfully transferred\r\n");
}

static ftp_result_t ftp_cmd_stor(ftp_data_t *ftp) {
    ftp->rest_offset = 0U;

    if (ftp->parameters[0] == '\0') {
        data_con_close(ftp);
        return ftp_send(ftp, "501 No file name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        data_con_close(ftp);
        return ftp_send(ftp, "500 Command line too long\r\n");
    }

    if (is_parent_dir_readonly(target_path)) {
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_received_failed++;
        ftp_stats_unlock();
        return ftp_send(ftp, "550 Permission denied (directory is read-only)\r\n");
    }

    if (FTP_F_STAT(target_path, &ftp->finfo) == FR_OK) {
        if ((ftp->finfo.fattrib & AM_DIR) || (ftp->finfo.fattrib & AM_RDO)) {
            data_con_close(ftp);
            ftp_stats_lock();
            FTP.stats.files_received_failed++;
            ftp_stats_unlock();
            return ftp_send(ftp, "550 Permission denied\r\n");
        }
    }

    FRESULT open_res = FTP_F_OPEN(&ftp->file, target_path, FA_CREATE_ALWAYS | FA_WRITE);
    if (open_res != FR_OK) {
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_received_failed++;
        ftp_stats_unlock();
        if (open_res == FR_DENIED || open_res == FR_WRITE_PROTECTED) {
            return ftp_send(ftp, "550 Permission denied (read-only file system)\r\n");
        }
        return ftp_send(ftp, "450 Can't open/create \"%s\"\r\n", ftp->parameters);
    }

    if (data_con_open(ftp) != FTP_RES_OK) {
        FTP_F_CLOSE(&ftp->file);
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_received_failed++;
        ftp_stats_unlock();
        return ftp_send(ftp, "425 Can't open data connection\r\n");
    }

    DEBUG_PRINT(ftp, "Receiving %s\r\n", target_path);
    netconn_set_recvtimeout(ftp->dataconn, FTP_STOR_RECV_TIMEOUT_MS);

    if (ftp_send(ftp, "150 Opening binary mode data connection\r\n") != FTP_RES_OK) {
        FTP_F_CLOSE(&ftp->file);
        data_con_close(ftp);
        ftp_stats_lock();
        FTP.stats.files_received_failed++;
        ftp_stats_unlock();
        return FTP_RES_ERROR;
    }

    uint32_t bytes_transferred = 0U;
    size_t buf_used = 0U;
    err_t con_err = ERR_OK;
    FRESULT file_err = FR_OK;

    while (1) {
        struct pbuf *rcvbuf = NULL;
        con_err = netconn_recv_tcp_pbuf(ftp->dataconn, &rcvbuf);

        if (con_err != ERR_OK) {
            if (rcvbuf != NULL) {
                pbuf_free(rcvbuf);
            }
            break;
        }

        for (struct pbuf *cur = rcvbuf; cur != NULL && file_err == FR_OK; cur = cur->next) {
            const uint8_t *src = (const uint8_t *)cur->payload;
            size_t rem = (size_t)cur->len;
            bytes_transferred += (uint32_t)rem;

            while (rem > 0U) {
                size_t space = FTP_BUF_SIZE - buf_used;
                size_t to_copy = (rem < space) ? rem : space;

                memcpy(ftp->ftp_buff + buf_used, src, to_copy);
                buf_used += to_copy;
                src += to_copy;
                rem -= to_copy;

                if (buf_used == FTP_BUF_SIZE) {
                    UINT bw = 0U;
                    file_err = FTP_F_WRITE(&ftp->file, ftp->ftp_buff, (UINT)FTP_BUF_SIZE, &bw);
                    if (file_err == FR_OK && bw != (UINT)FTP_BUF_SIZE) {
                        file_err = FR_INT_ERR;
                    }
                    buf_used = 0U;
                    if (file_err != FR_OK) {
                        break;
                    }
                }
            }
        }

        pbuf_free(rcvbuf);

        if (file_err != FR_OK) {
            break;
        }
    }

    /* Flush any remaining buffered bytes when the TCP stream closes normally */
    if (file_err == FR_OK && con_err == ERR_CLSD && buf_used > 0U) {
        UINT bw = 0U;
        file_err = FTP_F_WRITE(&ftp->file, ftp->ftp_buff, (UINT)buf_used, &bw);
        if (file_err == FR_OK && bw != (UINT)buf_used) {
            file_err = FR_INT_ERR;
        }
    }

    FTP_F_CLOSE(&ftp->file);
    data_con_close(ftp);

    if (file_err != FR_OK) {
        DEBUG_PRINT(ftp, "STOR file write error: %d\r\n", (int)file_err);
        ftp_stats_lock();
        FTP.stats.files_received_failed++;
        ftp_stats_unlock();
        return ftp_send(ftp, "451 Local write error during transfer\r\n");
    }

    if (con_err != ERR_CLSD) {
        DEBUG_PRINT(ftp, "STOR network error: %d\r\n", (int)con_err);
        ftp_stats_lock();
        FTP.stats.files_received_failed++;
        ftp_stats_unlock();
        return ftp_send(ftp, "426 Error during file transfer: %d\r\n", (int)con_err);
    }

    ftp_stats_lock();
    FTP.stats.files_received_successfully++;
    ftp_stats_unlock();

    DEBUG_PRINT(ftp, "Received %lu bytes\r\n", (unsigned long)bytes_transferred);
    return ftp_send(ftp, "226 File successfully transferred\r\n");
}

static ftp_result_t ftp_cmd_mkd(ftp_data_t *ftp) {
    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No directory name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        return ftp_send(ftp, "500 Command line too long\r\n");
    }
    if (is_parent_dir_readonly(target_path)) {
        return ftp_send(ftp, "550 Permission denied (directory is read-only)\r\n");
    }
    if (FTP_F_STAT(target_path, &ftp->finfo) == FR_OK) {
        return ftp_send(ftp, "521 \"%s\" directory already exists\r\n", ftp->parameters);
    }
    if (FTP_F_MKDIR(target_path) != FR_OK) {
        return ftp_send(ftp, "550 Can't create \"%s\"\r\n", ftp->parameters);
    }

    DEBUG_PRINT(ftp, "Created directory %s\r\n", target_path);
    return ftp_send(ftp, "257 \"%s\" created\r\n", target_path);
}

static ftp_result_t ftp_cmd_rmd(ftp_data_t *ftp) {
    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No directory name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        return ftp_send(ftp, "500 Command line too long\r\n");
    }
    if (strcmp(target_path, "/") == 0 || is_parent_dir_readonly(target_path)) {
        return ftp_send(ftp, "550 Permission denied (directory is read-only)\r\n");
    }
    if (FTP_F_STAT(target_path, &ftp->finfo) != FR_OK) {
        return ftp_send(ftp, "550 Directory \"%s\" not found\r\n", ftp->parameters);
    }
    if (!(ftp->finfo.fattrib & AM_DIR)) {
        return ftp_send(ftp, "550 \"%s\" is not a directory\r\n", ftp->parameters);
    }
    if (ftp->finfo.fattrib & AM_RDO) {
        return ftp_send(ftp, "550 Permission denied (directory is read-only)\r\n");
    }
    if (FTP_F_UNLINK(target_path) != FR_OK) {
        return ftp_send(ftp, "550 Can't remove \"%s\" (not empty or protected)\r\n", ftp->parameters);
    }

    return ftp_send(ftp, "250 \"%s\" removed\r\n", ftp->parameters);
}

static ftp_result_t ftp_cmd_rnfr(ftp_data_t *ftp) {
    ftp->path_rename[0] = '\0';

    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No file name\r\n");
    }

    char source_path[FTP_CWD_SIZE];
    strncpy(source_path, ftp->path, FTP_CWD_SIZE);
    source_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(source_path, ftp->parameters)) {
        return ftp_send(ftp, "500 Command line too long\r\n");
    }
    if (strcmp(source_path, "/") == 0 || is_parent_dir_readonly(source_path)) {
        return ftp_send(ftp, "550 Permission denied (read-only)\r\n");
    }
    if (FTP_F_STAT(source_path, &ftp->finfo) != FR_OK) {
        return ftp_send(ftp, "550 File \"%s\" not found\r\n", ftp->parameters);
    }
    if (ftp->finfo.fattrib & AM_RDO) {
        return ftp_send(ftp, "550 Permission denied (item is read-only)\r\n");
    }

    strncpy(ftp->path_rename, source_path, FTP_CWD_SIZE);
    ftp->path_rename[FTP_CWD_SIZE - 1U] = '\0';

    return ftp_send(ftp, "350 RNFR accepted - item exists, ready for destination\r\n");
}

static ftp_result_t ftp_cmd_rnto(ftp_data_t *ftp) {
    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No file name\r\n");
    }
    if (ftp->path_rename[0] == '\0') {
        return ftp_send(ftp, "503 Need RNFR before RNTO\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        ftp->path_rename[0] = '\0';
        return ftp_send(ftp, "500 Command line too long\r\n");
    }
    if (is_parent_dir_readonly(ftp->path_rename) || is_parent_dir_readonly(target_path)) {
        ftp->path_rename[0] = '\0';
        return ftp_send(ftp, "550 Permission denied (directory is read-only)\r\n");
    }
    if (FTP_F_STAT(target_path, &ftp->finfo) == FR_OK) {
        ftp->path_rename[0] = '\0';
        return ftp_send(ftp, "553 \"%s\" already exists\r\n", ftp->parameters);
    }

    FRESULT res = FTP_F_RENAME(ftp->path_rename, target_path);
    ftp->path_rename[0] = '\0';

    if (res != FR_OK) {
        return ftp_send(ftp, "451 Rename/move failure\r\n");
    }
    return ftp_send(ftp, "250 File successfully renamed or moved\r\n");
}

static ftp_result_t ftp_cmd_feat(ftp_data_t *ftp) {
    return ftp_send(ftp,
                    "211-Extensions supported:\r\n"
                    " EPSV\r\n"
                    " MDTM\r\n"
                    " MLSD\r\n"
                    " SIZE\r\n"
                    " REST STREAM\r\n"
                    " UTF8\r\n"
                    " SITE FREE\r\n"
                    "211 End\r\n");
}

static ftp_result_t ftp_cmd_syst(ftp_data_t *ftp) {
    /* Standard UNIX L8 system identifier ensures GUI clients parse LIST permissions reliably */
    return ftp_send(ftp, "215 UNIX Type: L8\r\n");
}

static ftp_result_t ftp_cmd_mdtm(ftp_data_t *ftp) {
    uint16_t date = 0U;
    uint16_t time = 0U;
    uint8_t gettime = date_time_get(ftp->parameters, &date, &time);
    const char *fname = ftp->parameters + gettime;

    if (fname[0] == '\0') {
        return ftp_send(ftp, "501 No file name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, fname)) {
        return ftp_send(ftp, "500 Command line too long\r\n");
    }
    if (FTP_F_STAT(target_path, &ftp->finfo) != FR_OK) {
        return ftp_send(ftp, "550 File \"%s\" not found\r\n", fname);
    }

    if (gettime == 0U) {
        return ftp_send(ftp, "213 %s\r\n",
                        date_time_to_str(ftp->date_str, sizeof(ftp->date_str),
                                         ftp->finfo.fdate, ftp->finfo.ftime));
    }

    if ((ftp->finfo.fattrib & AM_RDO) || is_parent_dir_readonly(target_path)) {
        return ftp_send(ftp, "550 Permission denied (read-only)\r\n");
    }

    ftp->finfo.fdate = date;
    ftp->finfo.ftime = time;
    if (FTP_F_UTIME(target_path, &ftp->finfo) == FR_OK) {
        return ftp_send(ftp, "200 Timestamp updated\r\n");
    }
    return ftp_send(ftp, "550 Unable to modify time\r\n");
}

static ftp_result_t ftp_cmd_size(ftp_data_t *ftp) {
    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 No file name\r\n");
    }

    char target_path[FTP_CWD_SIZE];
    strncpy(target_path, ftp->path, FTP_CWD_SIZE);
    target_path[FTP_CWD_SIZE - 1U] = '\0';

    if (!path_build(target_path, ftp->parameters)) {
        return ftp_send(ftp, "500 Command line too long\r\n");
    }

    if (FTP_F_STAT(target_path, &ftp->finfo) != FR_OK || (ftp->finfo.fattrib & AM_DIR)) {
        return ftp_send(ftp, "550 No such file\r\n");
    }

    return ftp_send(ftp, "213 %lu\r\n", (unsigned long)ftp->finfo.fsize);
}

static ftp_result_t ftp_cmd_site(ftp_data_t *ftp) {
    if (ftp_strcasecmp(ftp->parameters, "FREE") == 0) {
        FATFS fs_dummy = { 0 };
        FATFS *fs = &fs_dummy;
        uint32_t free_clust = 0U;

        if (FTP_F_GETFREE("0:", &free_clust, &fs) != FR_OK || fs == NULL) {
            return ftp_send(ftp, "550 Error getting free space\r\n");
        }

        uint64_t total_clust = (fs->n_fatent >= 2U) ? (uint64_t)(fs->n_fatent - 2U) : 0ULL;
        unsigned long free_mb  = (unsigned long)(((uint64_t)free_clust * (uint64_t)fs->csize) >> 11U);
        unsigned long total_mb = (unsigned long)((total_clust * (uint64_t)fs->csize) >> 11U);

        return ftp_send(ftp, "211 %lu MB free of %lu MB capacity\r\n", free_mb, total_mb);
    }

    return ftp_send(ftp, "550 Unknown SITE command\r\n");
}

static ftp_result_t ftp_cmd_stat(ftp_data_t *ftp) {
    /* RFC 959 specifies 211 for system status (221 means closing connection!) */
    uint32_t timeout_sec = ((uint32_t)FTP_SERVER_INACTIVE_CNT * (uint32_t)FTP_SERVER_READ_TIMEOUT_MS) / 1000U;
    return ftp_send(ftp, "211 FTP Server status: logged in, inactivity timeout %lu s\r\n",
                    (unsigned long)timeout_sec);
}

static ftp_result_t ftp_cmd_auth(ftp_data_t *ftp) {
    return ftp_send(ftp, "504 Security mechanism not implemented\r\n");
}

static ftp_result_t ftp_cmd_user(ftp_data_t *ftp) {
    /* Reset previous login state if USER is issued mid-session */
    ftp->user = FTP_USER_NONE;

    if (FTP_USER_NAME_OK(ftp->parameters)) {
        ftp->user = FTP_USER_USER_NO_PASS;
        return ftp_send(ftp, "331 OK. Password required\r\n");
    }
    return ftp_send(ftp, "530 Username not known\r\n");
}

static ftp_result_t ftp_cmd_pass(ftp_data_t *ftp) {
    if (ftp->user != FTP_USER_USER_NO_PASS) {
        return ftp_send(ftp, "503 Login with USER first\r\n");
    }
    if (FTP_USER_PASS_OK(ftp->parameters)) {
        ftp->user = FTP_USER_USER_LOGGED_IN;
        strcpy(ftp->path, "/");
        return ftp_send(ftp, "230 OK, logged in\r\n");
    }
    ftp->user = FTP_USER_NONE;
    return ftp_send(ftp, "530 Password not correct\r\n");
}

static ftp_result_t ftp_cmd_rest(ftp_data_t *ftp) {
    if (ftp->parameters[0] == '\0') {
        return ftp_send(ftp, "501 Missing restart offset\r\n");
    }

    char *endptr = NULL;
    unsigned long offset = strtoul(ftp->parameters, &endptr, 10);
    if (endptr == ftp->parameters || *endptr != '\0') {
        return ftp_send(ftp, "501 Invalid restart position\r\n");
    }

#ifdef FTP_F_LSEEK
    ftp->rest_offset = (uint32_t)offset;
    return ftp_send(ftp, "350 Restarting at %lu. Send RETR to initiate transfer\r\n", offset);
#else
    if (offset == 0UL) {
        ftp->rest_offset = 0U;
        return ftp_send(ftp, "350 Restarting at 0\r\n");
    }
    return ftp_send(ftp, "502 Restart at non-zero offset not supported\r\n");
#endif
}

/* Dispatch table including RFC 959 / X-extension aliases used by Windows & CLI clients */
static const ftp_cmd_t ftpd_commands[] = {
    /* Pre-authentication / session negotiation commands */
    { "USER", ftp_cmd_user, false },
    { "PASS", ftp_cmd_pass, false },
    { "AUTH", ftp_cmd_auth, false },
    { "FEAT", ftp_cmd_feat, false },
    { "SYST", ftp_cmd_syst, false },
    { "OPTS", ftp_cmd_opts, false },
    { "NOOP", ftp_cmd_noop, false },

    /* Authenticated session commands */
    { "PWD",  ftp_cmd_pwd,  true  },
    { "XPWD", ftp_cmd_pwd,  true  },
    { "CWD",  ftp_cmd_cwd,  true  },
    { "XCWD", ftp_cmd_cwd,  true  },
    { "CDUP", ftp_cmd_cdup, true  },
    { "XCUP", ftp_cmd_cdup, true  },
    { "MODE", ftp_cmd_mode, true  },
    { "STRU", ftp_cmd_stru, true  },
    { "TYPE", ftp_cmd_type, true  },
    { "PASV", ftp_cmd_pasv, true  },
    { "EPSV", ftp_cmd_epsv, true  },
    { "PORT", ftp_cmd_port, true  },
    { "NLST", ftp_cmd_list, true  },
    { "LIST", ftp_cmd_list, true  },
    { "MLSD", ftp_cmd_mlsd, true  },
    { "DELE", ftp_cmd_dele, true  },
    { "RETR", ftp_cmd_retr, true  },
    { "STOR", ftp_cmd_stor, true  },
    { "MKD",  ftp_cmd_mkd,  true  },
    { "XMKD", ftp_cmd_mkd,  true  },
    { "RMD",  ftp_cmd_rmd,  true  },
    { "XRMD", ftp_cmd_rmd,  true  },
    { "RNFR", ftp_cmd_rnfr, true  },
    { "RNTO", ftp_cmd_rnto, true  },
    { "MDTM", ftp_cmd_mdtm, true  },
    { "SIZE", ftp_cmd_size, true  },
    { "SITE", ftp_cmd_site, true  },
    { "STAT", ftp_cmd_stat, true  },
    { "REST", ftp_cmd_rest, true  },
    { "ABOR", ftp_cmd_abor, true  },
    { NULL,   NULL,         false }
};

static ftp_result_t ftp_process_command(ftp_data_t *ftp, bool *quit) {
    if (ftp->command[0] == '\0') {
        return FTP_RES_OK;
    }

    if (strcmp(ftp->command, "QUIT") == 0) {
        *quit = true;
        return ftp_send(ftp, "221 Goodbye\r\n");
    }

    const ftp_cmd_t *cmd = ftpd_commands;
    while (cmd->cmd != NULL && cmd->func != NULL) {
        if (strcmp(cmd->cmd, ftp->command) == 0) {
            break;
        }
        cmd++;
    }

    if (cmd->cmd == NULL || cmd->func == NULL) {
        return ftp_send(ftp, "500 Unknown command\r\n");
    }

    if (cmd->requires_auth && !FTP_IS_LOGGED_IN(ftp)) {
        return ftp_send(ftp, "530 Please login with USER and PASS\r\n");
    }

    FTP_CMD_BEGIN_CALLBACK(cmd->cmd);
    ftp_result_t res = cmd->func(ftp);
    FTP_CMD_END_CALLBACK(cmd->cmd);

    return res;
}

/* ============================================================================
 * Client Session & Server Listener Tasks
 * ============================================================================ */

/**
 * @brief Serve an accepted FTP control connection until QUIT, timeout, or disconnect.
 */
static void ftp_service(struct netconn *ctrlcn, ftp_data_t *ftp, volatile bool *stop) {
    uint16_t dummy_port = 0U;
    ip4_addr_t ippeer;

    strcpy(ftp->path, "/");
    ftp->path_rename[0] = '\0';

    ftp->ctrlconn = ctrlcn;
    ftp->inbuf = NULL;
    ftp->inbuf_offset = 0U;
    ftp->listdataconn = NULL;
    ftp->dataconn = NULL;
    ftp->data_port = 0U;
    ftp->rest_offset = 0U;
    ftp->data_conn_mode = DCM_NOT_SET;
    ftp->user = FTP_USER_NONE;

    netconn_addr(ftp->ctrlconn, &ftp->ipserver, &dummy_port);
    netconn_peer(ftp->ctrlconn, &ippeer, &dummy_port);

    netconn_set_recvtimeout(ftp->ctrlconn, FTP_SERVER_READ_TIMEOUT_MS);
    netconn_set_sendtimeout(ftp->ctrlconn, FTP_SERVER_WRITE_TIMEOUT_MS);

    if (ftp_send(ftp, "220 CMS FTP Server Ready (Version %s)\r\n", FTP_VERSION) == FTP_RES_OK) {
        DEBUG_PRINT(ftp, "Client session started\r\n");
        bool quit = false;

        while (!quit) {
            ftp_result_t read_res = ftp_read_and_parse_command(ftp, stop);
            if (read_res == FTP_RES_SYNTAX_ERR) {
                if (ftp_send(ftp, "500 Command line too long\r\n") != FTP_RES_OK) {
                    break;
                }
                continue;
            }
            if (read_res == FTP_RES_TIMEOUT) {
                (void)ftp_send(ftp, "421 Timeout - closing control connection\r\n");
                break;
            }
            if (read_res != FTP_RES_OK) {
                break;
            }
            if (ftp_process_command(ftp, &quit) != FTP_RES_OK) {
                break;
            }
        }
    }

    if (ftp->inbuf != NULL) {
        netbuf_delete(ftp->inbuf);
        ftp->inbuf = NULL;
        ftp->inbuf_offset = 0U;
    }

    data_con_close(ftp);
    DEBUG_PRINT(ftp, "Client session ended\r\n");
}

/**
 * @brief Worker task handling one FTP client slot; sleeps on RTOS task notification when idle.
 */
static void ftp_task(void *param) {
    if (param == NULL) {
        FTP_CRITICAL_ERROR_HANDLER();
    }

    server_stru_t *slot = (server_stru_t *)param;
    slot->ftp_data.ftp_con_num = slot->number;
    slot->busy = false;

    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (slot->ftp_connection != NULL) {
            slot->busy = true;

            ftp_stats_lock();
            FTP.stats.clients_connected++;
            FTP.stats.clients_active++;
            ftp_stats_unlock();

            FTP_CONNECTED_CALLBACK();
            FTP_LOG_PRINT("FTP slot %u connected\r\n", (unsigned int)slot->number);

            ftp_service(slot->ftp_connection, &slot->ftp_data, &slot->stop);

            netconn_close(slot->ftp_connection);
            if (netconn_delete(slot->ftp_connection) != ERR_OK) {
                FTP_LOG_PRINT("Client control netconn_delete error\r\n");
            }
            slot->ftp_connection = NULL;

            FTP_LOG_PRINT("FTP slot %u disconnected\r\n", (unsigned int)slot->number);
            FTP_DISCONNECTED_CALLBACK();

            ftp_stats_lock();
            FTP.stats.clients_disconnected++;
            if (FTP.stats.clients_active > 0U) {
                FTP.stats.clients_active--;
            }
            ftp_stats_unlock();

            slot->busy = false;
        }
    }
}

static struct netconn* ftp_starting(void) {
    if (FTP.port == 0U) {
        FTP_LOG_PRINT("FTP server port is 0\r\n");
        ftp_set_error(FTP_ERROR_PORT_IS_ZERO);
        return NULL;
    }

    struct netconn *ftp_srv_conn = netconn_new(NETCONN_TCP);
    if (ftp_srv_conn == NULL) {
        FTP_LOG_PRINT("Failed to create server listening netconn\r\n");
        ftp_set_error(FTP_ERROR_SERVER_NETCONN_NEW);
        return NULL;
    }

#if defined(SO_REUSE) && (SO_REUSE == 1)
    ip_set_option(ftp_srv_conn->pcb.tcp, SOF_REUSEADDR);
#endif

    if (netconn_bind(ftp_srv_conn, IP_ADDR_ANY, FTP.port) != ERR_OK) {
        FTP_LOG_PRINT("Failed to bind FTP server to port %u\r\n", (unsigned int)FTP.port);
        netconn_delete(ftp_srv_conn);
        ftp_set_error(FTP_ERROR_BIND_TO_PORT);
        return NULL;
    }

    if (netconn_listen(ftp_srv_conn) != ERR_OK) {
        FTP_LOG_PRINT("Failed to put FTP server netconn into LISTEN state\r\n");
        netconn_delete(ftp_srv_conn);
        ftp_set_error(FTP_ERROR_SERVER_NETCONN_LISTEN);
        return NULL;
    }

    netconn_set_recvtimeout(ftp_srv_conn, FTP_PSV_ACCEPT_TIMEOUT_MS);
    FTP.status = FTP_RUNNING;
    FTP_LOG_PRINT("FTP server listening on port %u\r\n", (unsigned int)FTP.port);
    return ftp_srv_conn;
}

static void ftp_running(struct netconn *ftp_srv_conn) {
    struct netconn *ftp_client_conn = NULL;
    if (netconn_accept(ftp_srv_conn, &ftp_client_conn) == ERR_OK && ftp_client_conn != NULL) {
        uint8_t index = 0U;
        for (index = 0U; index < (uint8_t)FTP_NBR_CLIENTS; index++) {
            if (ftp_links[index].ftp_connection == NULL && !ftp_links[index].busy) {
                break;
            }
        }

        if (index >= (uint8_t)FTP_NBR_CLIENTS) {
            ftp_stats_lock();
            FTP.stats.clients_denied++;
            ftp_stats_unlock();

            FTP_LOG_PRINT("FTP connection denied: all %u slots busy\r\n", (unsigned int)FTP_NBR_CLIENTS);
            netconn_set_recvtimeout(ftp_client_conn, FTP_SERVER_READ_TIMEOUT_MS);
            netconn_set_sendtimeout(ftp_client_conn, FTP_SERVER_WRITE_TIMEOUT_MS);

            if (ftp_netconn_write(ftp_client_conn, no_conn_allowed, strlen(no_conn_allowed)) != FTP_RES_OK) {
                FTP_LOG_PRINT("Denied client write error\r\n");
            }
            netconn_close(ftp_client_conn);
            if (netconn_delete(ftp_client_conn) != ERR_OK) {
                FTP_LOG_PRINT("Denied client netconn_delete error\r\n");
            }
        } else {
            ftp_links[index].stop = false;
            ftp_links[index].busy = true;
            ftp_links[index].ftp_connection = ftp_client_conn;
            xTaskNotifyGive(ftp_links[index].task_handle);
        }
    }
}

static void ftp_stopping(struct netconn **p_ftp_srv_conn) {
    if (p_ftp_srv_conn != NULL && *p_ftp_srv_conn != NULL) {
        netconn_close(*p_ftp_srv_conn);
        if (netconn_delete(*p_ftp_srv_conn) != ERR_OK) {
            FTP_LOG_PRINT("Server listening netconn_delete error\r\n");
            ftp_set_error(FTP_ERROR_SERVER_NETCONN_DELETE);
        }
        *p_ftp_srv_conn = NULL;
    }

    for (uint8_t index = 0U; index < (uint8_t)FTP_NBR_CLIENTS; ++index) {
        if (ftp_links[index].busy) {
            ftp_links[index].stop = true;
        }
    }

    bool all_tasks_stopped = false;
    for (uint8_t cnt = 0U; cnt < 12U; ++cnt) {
        bool any_running = false;
        for (uint8_t index = 0U; index < (uint8_t)FTP_NBR_CLIENTS; ++index) {
            if (ftp_links[index].busy) {
                any_running = true;
                break;
            }
        }
        if (!any_running) {
            all_tasks_stopped = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    if (!all_tasks_stopped) {
        FTP_LOG_PRINT("Timed out waiting for active FTP client tasks to terminate\r\n");
        ftp_set_error(FTP_ERROR_NOT_ALL_TASK_DISABLED);
    }
}

static void ftp_server(void *argument) {
    UNUSED(argument);
    struct netconn *ftp_srv_conn = NULL;

    while (1) {
        switch (FTP.status) {
        case FTP_IDLE:
            vTaskDelay(pdMS_TO_TICKS(500));
            break;
        case FTP_STARTING:
            ftp_srv_conn = ftp_starting();
            break;
        case FTP_RUNNING:
            ftp_running(ftp_srv_conn);
            break;
        case FTP_STOPPING:
            ftp_stopping(&ftp_srv_conn);
            if (FTP.status == FTP_STOPPING) {
                FTP.status = FTP_IDLE;
            }
            break;
        case FTP_ERROR_STOPPING:
            ftp_stopping(&ftp_srv_conn);
            FTP.status = FTP_ERROR;
            break;
        case FTP_ERROR:
        default:
            vTaskDelay(pdMS_TO_TICKS(1000));
            break;
        }
    }
}

/* ============================================================================
 * Public API Functions
 * ============================================================================ */

void ftp_init(void) {
    if (FTP.inited) {
        return;
    }

    FTP.inited = true;
    memset(ftp_links, 0, sizeof(ftp_links));
    FTP.stats.clients_max = FTP_NBR_CLIENTS;

    if (FTP.port == 0U) {
        FTP.port = FTP_SERVER_PORT;
    }

    FTP.stats_mutex = xSemaphoreCreateRecursiveMutex();
    if (FTP.stats_mutex == NULL) {
        FTP_CRITICAL_ERROR_HANDLER();
    }
    FTP_MUTEX_POST_INIT_HANDLE(FTP.stats_mutex);

    char name[configMAX_TASK_NAME_LEN + 1] = { 0 };
    for (uint8_t index = 0U; index < (uint8_t)FTP_NBR_CLIENTS; ++index) {
        server_stru_t *slot = &ftp_links[index];
        slot->number = index;
        snprintf(name, configMAX_TASK_NAME_LEN, "ftp_cli_%u", (unsigned int)slot->number);

#if FTP_CLIENT_TASK_STATIC == 1
        slot->task_handle = xTaskCreateStatic(
            ftp_task,
            name,
            FTP_CLIENT_TASK_STACK_SIZE,
            slot,
            FTP_CLIENT_TASK_PRIORITY,
            slot->task_stack,
            &slot->task_static);
        if (slot->task_handle == NULL) {
            FTP_CRITICAL_ERROR_HANDLER();
        }
#else
        if (xTaskCreate(
                ftp_task,
                name,
                FTP_CLIENT_TASK_STACK_SIZE,
                slot,
                FTP_CLIENT_TASK_PRIORITY,
                &slot->task_handle) != pdPASS) {
            FTP_CRITICAL_ERROR_HANDLER();
        }
#endif
    }

    if (xTaskCreate(
            ftp_server,
            "ftp_server",
            FTP_SERVER_TASK_STACK_SIZE,
            NULL,
            FTP_SERVER_TASK_PRIORITY,
            &FTP.server_task_handle) != pdPASS) {
        FTP_CRITICAL_ERROR_HANDLER();
    }
}

void ftp_start(void) {
    if (FTP.status == FTP_IDLE || FTP.status == FTP_ERROR) {
        FTP.status = FTP_STARTING;
        FTP_LOG_PRINT("FTP start requested\r\n");
    }
}

void ftp_stop(void) {
    if (FTP.status == FTP_RUNNING) {
        FTP.status = FTP_STOPPING;
        FTP_LOG_PRINT("FTP stop requested\r\n");
    }
}

uint32_t ftp_get_errors(void) {
    return FTP.errors;
}

void ftp_clear_errors(void) {
    if (FTP.status == FTP_ERROR) {
        FTP.errors = 0U;
    }
}

void ftp_set_username(const char *name) {
    if (name == NULL) {
        return;
    }
    strncpy(ftp_user_name, name, FTP_USER_NAME_LEN);
    ftp_user_name[FTP_USER_NAME_LEN] = '\0';
}

void ftp_set_password(const char *pass) {
    if (pass == NULL) {
        return;
    }
    strncpy(ftp_user_pass, pass, FTP_USER_PASS_LEN);
    ftp_user_pass[FTP_USER_PASS_LEN] = '\0';
}

ftp_status_t ftp_get_status(void) {
    return FTP.status;
}

void ftp_set_port(uint16_t port) {
    FTP.port = port;
}

uint16_t ftp_get_port(void) {
    return FTP.port;
}

const ftp_stats_t* FTP_GetStats(void) {
    return &FTP.stats;
}
