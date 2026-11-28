/* Two-port serial console, see console_io.h.
 *
 * Provenance: copied from spikes/s1_usb_sd/main/console_io.c (MIT, same author), unchanged
 * apart from this note; that copy was flashed and used on this board.
 *
 * UART0: the UART driver is installed for receiving only. Transmission keeps using IDF's
 * console path (the VFS writes straight into the UART FIFO), exactly as before the driver
 * was installed, so log output and panic output are unchanged.
 *
 * USB-Serial/JTAG: IDF drives it as the secondary console in "no driver" mode, which only
 * transmits. Its receive FIFO is read here directly through the HAL every 15 ms. Nothing
 * else reads that FIFO, and USB flow control holds further host data back while the FIFO
 * is full, so polling loses no characters. Installing IDF's usb_serial_jtag driver instead
 * would put an interrupt handler next to the console's own direct FIFO writes.
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_console.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include "hal/usb_serial_jtag_ll.h"
#endif

#include "console_io.h"

#define CON_LINE_MAX      256
#define CON_QUEUE_LEN     4
#define CON_EXEC_STACK    8192 /* commands run on this stack */
#define CON_EXEC_PRIO     3
#define CON_READER_STACK  3072
#define CON_READER_PRIO   4
#define CON_UART_RX_BUF   1024
#define CON_USJ_POLL_MS   15

static const char *TAG = "console";

typedef struct {
    char text[CON_LINE_MAX];
} con_line_t;

typedef struct {
    char buf[CON_LINE_MAX];
    size_t len;
    bool after_cr;
    uint8_t esc; /* 0 none, 1 after ESC, 2 inside an escape sequence */
} con_reader_t;

static QueueHandle_t s_lines;
static SemaphoreHandle_t s_run_lock;

/* Echo, prompt and other output without a newline. IDF's output-only USB-Serial/JTAG path
 * sends its FIFO to the host only when it writes a '\n', so without the explicit flush the
 * prompt and the echo of typed characters would sit in the FIFO until the next line. */
static void con_echo(const char *s)
{
    fputs(s, stdout);
    fflush(stdout);
#if SOC_USB_SERIAL_JTAG_SUPPORTED && CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
    usb_serial_jtag_ll_txfifo_flush();
#endif
}

/* One received character. Runs in the reader task of the port it came from. */
static void con_feed(con_reader_t *r, uint8_t c)
{
    if (r->esc == 1) {
        r->esc = (c == '[' || c == 'O') ? 2 : 0;
        return;
    }
    if (r->esc == 2) {
        if (c >= 0x40 && c <= 0x7E) {
            r->esc = 0; /* final byte of a cursor-key sequence */
        }
        return;
    }
    if (c == 0x1B) {
        r->esc = 1;
        return;
    }
    if (c == '\n' && r->after_cr) {
        r->after_cr = false; /* the LF of a CR LF pair */
        return;
    }
    r->after_cr = (c == '\r');

    if (c == '\r' || c == '\n') {
        con_echo("\n");
        con_line_t line;
        r->buf[r->len] = '\0';
        strlcpy(line.text, r->buf, sizeof(line.text));
        r->len = 0;
        if (xQueueSend(s_lines, &line, 0) != pdTRUE) {
            con_echo("(console busy: line dropped, type it again when the prompt is back)\n");
        }
        return;
    }
    if (c == 0x08 || c == 0x7F) { /* Backspace / Delete */
        if (r->len > 0) {
            r->len--;
            con_echo("\b \b");
        }
        return;
    }
    if (c == 0x15) { /* Ctrl+U */
        while (r->len > 0) {
            r->len--;
            con_echo("\b \b");
        }
        return;
    }
    if (c == 0x03) { /* Ctrl+C */
        r->len = 0;
        con_echo("^C\n" CONSOLE_PROMPT);
        return;
    }
    if (c >= 0x20 && c < 0x7F && r->len < CON_LINE_MAX - 1) {
        r->buf[r->len++] = (char)c;
        const char s[2] = { (char)c, '\0' };
        con_echo(s);
    }
}

static void con_uart_reader(void *arg)
{
    (void)arg;
    static con_reader_t r;
    uint8_t b[64];
    for (;;) {
        const int n = uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, b, sizeof(b), pdMS_TO_TICKS(50));
        for (int i = 0; i < n; i++) {
            con_feed(&r, b[i]);
        }
    }
}

#if SOC_USB_SERIAL_JTAG_SUPPORTED
static void con_usj_reader(void *arg)
{
    (void)arg;
    static con_reader_t r;
    uint8_t b[64];
    for (;;) {
        if (!usb_serial_jtag_ll_rxfifo_data_available()) {
            vTaskDelay(pdMS_TO_TICKS(CON_USJ_POLL_MS));
            continue;
        }
        const int n = usb_serial_jtag_ll_read_rxfifo(b, sizeof(b));
        for (int i = 0; i < n; i++) {
            con_feed(&r, b[i]);
        }
    }
}
#endif

static void con_executor(void *arg)
{
    (void)arg;
    static con_line_t line;
    /* let app_main return first, so its "Returned from app_main()" log line does not land
     * behind the first prompt */
    vTaskDelay(pdMS_TO_TICKS(100));
    con_echo(CONSOLE_PROMPT);
    for (;;) {
        xQueueReceive(s_lines, &line, portMAX_DELAY);
        console_io_run(line.text);
        con_echo(CONSOLE_PROMPT);
    }
}

int console_io_run(const char *line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    if (*line == '\0') {
        return 0;
    }
    int ret = 0;
    xSemaphoreTake(s_run_lock, portMAX_DELAY);
    const esp_err_t err = esp_console_run(line, &ret);
    xSemaphoreGive(s_run_lock);
    if (err == ESP_ERR_NOT_FOUND) {
        printf("unknown command; type \"help\" for the list\n");
        return -1;
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return 0; /* nothing but separators */
    }
    if (err != ESP_OK) {
        printf("could not run the command: %s\n", esp_err_to_name(err));
        return -1;
    }
    return ret;
}

esp_err_t console_io_init(void)
{
    s_run_lock = xSemaphoreCreateMutex();
    s_lines = xQueueCreate(CON_QUEUE_LEN, sizeof(con_line_t));
    if (s_run_lock == NULL || s_lines == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_console_config_t cfg = ESP_CONSOLE_CONFIG_DEFAULT();
    cfg.max_cmdline_length = CON_LINE_MAX;
    cfg.max_cmdline_args = 16;
    return esp_console_init(&cfg);
}

esp_err_t console_io_start(void)
{
    /* Receive side of UART0 only; see the file comment. */
    esp_err_t err = uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, CON_UART_RX_BUF, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART%d input unavailable: %s", CONFIG_ESP_CONSOLE_UART_NUM, esp_err_to_name(err));
    } else if (xTaskCreate(con_uart_reader, "con_uart", CON_READER_STACK, NULL, CON_READER_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (xTaskCreate(con_usj_reader, "con_usj", CON_READER_STACK, NULL, CON_READER_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#endif
    if (xTaskCreate(con_executor, "console", CON_EXEC_STACK, NULL, CON_EXEC_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
