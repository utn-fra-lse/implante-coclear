#include "api_rest.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "pico/util/queue.h"

#include "lwip/ip4_addr.h"
#include "lwip/init.h"
#include "lwip/apps/httpd.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// Variable global que define el origen actual (PIO por defecto)
volatile input_source_t current_source = SOURCE_PIO;

// Referencia a la cola y contadores PIO definidos en el main
extern queue_t g_queue;
extern volatile uint32_t g_pio_pulse_count;
extern volatile uint32_t g_pio_drop_count;

// Buffer circular liviano de las últimas tramas recibidas por PIO
#define PIO_LOG_SIZE 8

typedef struct {
    uint32_t seq;
    uint16_t trama;
    uint8_t status;
} pio_log_entry_t;

static pio_log_entry_t pio_log[PIO_LOG_SIZE];
static uint32_t pio_seq = 0;
static uint32_t pio_ok_count = 0;
static uint32_t pio_err_count = 0;
static const char *pio_ssi_tags[] = { "pio" };

static const char *source_to_str(input_source_t src) {
    switch (src) {
        case SOURCE_PIO:  return "PIO";
        case SOURCE_USB:  return "USB";
        case SOURCE_REST: return "REST";
        default:          return "PIO";
    }
}

void api_rest_record_pio_frame(uint16_t trama, trama_status_t status) {
    cyw43_arch_lwip_begin();
    pio_seq++;
    if (status == TRAMA_OK) {
        pio_ok_count++;
    } else {
        pio_err_count++;
    }
    pio_log_entry_t *slot = &pio_log[(pio_seq - 1u) % PIO_LOG_SIZE];
    slot->seq = pio_seq;
    slot->trama = trama;
    slot->status = (uint8_t)status;
    cyw43_arch_lwip_end();
}

static u16_t pio_ssi_handler(int iIndex, char *pcInsert, int iInsertLen
#if LWIP_HTTPD_SSI_MULTIPART
        , u16_t current_tag_part, u16_t *next_tag_part
#endif
) {
#if LWIP_HTTPD_SSI_MULTIPART
    (void)next_tag_part;
    if (current_tag_part > 0) return 0;
#endif
    if (iIndex != 0 || iInsertLen <= 0) return 0;

    int pos = snprintf(pcInsert, (size_t)iInsertLen,
        "{\"src\":\"%s\",\"ok\":%lu,\"err\":%lu,\"p\":%lu,\"d\":%lu,\"seq\":%lu,\"f\":[",
        source_to_str(current_source),
        (unsigned long)pio_ok_count,
        (unsigned long)pio_err_count,
        (unsigned long)g_pio_pulse_count,
        (unsigned long)g_pio_drop_count,
        (unsigned long)pio_seq);
    if (pos < 0 || pos >= iInsertLen) return 0;

    uint32_t count = pio_seq < PIO_LOG_SIZE ? pio_seq : PIO_LOG_SIZE;
    uint32_t start_seq = pio_seq - count + 1u;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (start_seq + i - 1u) % PIO_LOG_SIZE;
        int n = snprintf(pcInsert + pos, (size_t)(iInsertLen - pos),
            "%s[%lu,%u,%u]",
            i > 0 ? "," : "",
            (unsigned long)pio_log[idx].seq,
            (unsigned)pio_log[idx].trama,
            (unsigned)pio_log[idx].status);
        if (n < 0 || pos + n >= iInsertLen - 2) break;
        pos += n;
    }

    int end = snprintf(pcInsert + pos, (size_t)(iInsertLen - pos), "]}");
    if (end > 0 && pos + end < iInsertLen) {
        pos += end;
    }
    return (u16_t)pos;
}

#if LWIP_HTTPD_SUPPORT_POST
// Puntero para gestionar la conexión POST actual de lwIP
static void *current_connection = NULL;
static char current_uri[32];
#endif


// 1. Inicialización de Wi-Fi y Servidor HTTP
void api_rest_init(void) {
    printf("Iniciando Wi-Fi (Modo STA)...\n");
    cyw43_arch_enable_sta_mode();

    // WIFI_SSID y WIFI_PASSWORD vienen definidos desde el CMakeLists.txt
    uint8_t attempts = 0;
    while (cyw43_arch_wifi_connect_timeout_ms(WIFI_SSID, WIFI_PASSWORD, CYW43_AUTH_WPA2_AES_PSK, 5000) && attempts < 5) {
        printf("Error: No se pudo conectar al Wi-Fi. Reintentando...\n");
        sleep_ms(1000);
        attempts++;
    }
    if (attempts == 5) {
        printf("Error: No se pudo conectar al Wi-Fi después de varios intentos.\n");
        return;
    }
    printf("Conectado! IP Asignada: %s\n", ip4addr_ntoa(netif_ip4_addr(netif_list)));

    // Iniciar servidor HTTP y handler SSI para monitor PIO
    cyw43_arch_lwip_begin();
    httpd_init();
    http_set_ssi_handler(pio_ssi_handler, pio_ssi_tags, 1);
    cyw43_arch_lwip_end();
    
    printf("Servidor REST iniciado en puerto 80.\n");
}

#if LWIP_HTTPD_SUPPORT_POST

// 2. Filtro de inicio de petición POST
err_t httpd_post_begin(void *connection, const char *uri, const char *http_request,
        u16_t http_request_len, int content_len, char *response_uri,
        u16_t response_uri_len, u8_t *post_auto_wnd) {
            
    // Bloquear si ya hay una conexión procesándose
    if (current_connection != NULL) return ERR_VAL;

    // Aceptar solo nuestros endpoints de la API
    if (strcmp(uri, "/api/source") == 0 || strcmp(uri, "/api/estimulo") == 0) {
        current_connection = connection;
        strncpy(current_uri, uri, sizeof(current_uri) - 1);
        *post_auto_wnd = 1;
        return ERR_OK;
    }
    return ERR_VAL;
}

// Helper para extraer parámetros 'x-www-form-urlencoded' (ej. source=USB)
static char *httpd_param_value(struct pbuf *p, const char *param_name, char *value_buf, size_t value_buf_len) {
    size_t param_len = strlen(param_name);
    u16_t param_pos = pbuf_memfind(p, param_name, param_len, 0);
    if (param_pos != 0xFFFF) {
        u16_t param_value_pos = param_pos + param_len;
        u16_t param_value_len = 0;
        u16_t tmp = pbuf_memfind(p, "&", 1, param_value_pos);
        if (tmp != 0xFFFF) {
            param_value_len = tmp - param_value_pos;
        } else {
            param_value_len = p->tot_len - param_value_pos;
        }
        if (param_value_len > 0 && param_value_len < value_buf_len) {
            char *result = (char *)pbuf_get_contiguous(p, value_buf, value_buf_len, param_value_len, param_value_pos);
            if (result) {
                result[param_value_len] = 0;
                return result;
            }
        }
    }
    return NULL;
}

// 3. Recepción y procesamiento del Payload
err_t httpd_post_receive_data(void *connection, struct pbuf *p) {
    err_t ret = ERR_VAL;
    if (p == NULL) return ret;
    
    if (current_connection == connection) {
        char buf[16]; // Buffer de extracción para los valores (ej. "REST" o "0xABCD")
        
        if (strcmp(current_uri, "/api/source") == 0) {
            char *val = httpd_param_value(p, "source=", buf, sizeof(buf));
            if (val) {
                if (strcmp(val, "PIO") == 0) current_source = SOURCE_PIO;
                else if (strcmp(val, "USB") == 0) current_source = SOURCE_USB;
                else if (strcmp(val, "REST") == 0) current_source = SOURCE_REST;
                ret = ERR_OK;
                printf("Fuente de datos cambiada a: %s\n", val);
            }
        } 
        else if (strcmp(current_uri, "/api/estimulo") == 0) {
            char *val = httpd_param_value(p, "data=", buf, sizeof(buf));
            if (val) {
                // Convertir string hex "0xABCD" a entero y encolar
                uint16_t rx_trama = (uint16_t)strtol(val, NULL, 16);
                printf("Trama REST recibida: 0x%04X\n", rx_trama);
                queue_try_add(&g_queue, &rx_trama);
                ret = ERR_OK;
            }
        }
    }
    
    pbuf_free(p); // Liberar siempre el buffer de red
    return ret;
}

// 4. Finalización y Respuesta HTTP
void httpd_post_finished(void *connection, char *response_uri, u16_t response_uri_len) {
    if (current_connection == connection) {
        // Redirigir la respuesta a un HTML de éxito (o index) alojado en el servidor
        snprintf(response_uri, response_uri_len, "/index.shtml");
        current_connection = NULL;
    }
}
#endif