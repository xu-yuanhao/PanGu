#include <driver/uart.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

void probe(void);

void send_line(const char *s) {
    uart_write_bytes(UART_NUM_0, s, strlen(s));
    uart_write_bytes(UART_NUM_0, "\r\n", 2);
}

int receive_line(char *out, size_t cap, unsigned timeout) {
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout * 1000;
    size_t n = 0;
    while (cap) {
        int64_t left = deadline - esp_timer_get_time();
        if (left <= 0) return 0;
        char c;
        TickType_t ticks = pdMS_TO_TICKS((left + 999) / 1000);
        if (uart_read_bytes(UART_NUM_0, &c, 1, ticks) != 1) return 0;
        if (c == '\r') continue;
        if (c == '\n') {
            out[n] = 0;
            return 1;
        }
        if (n + 1 >= cap) return 0;
        out[n++] = c;
    }
    return 0;
}

static void task(void *arg) {
    (void)arg;
    probe();
    vTaskDelete(NULL);
}

void app_main(void) {
    const uart_config_t config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_0, &config));
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_rx_timeout(UART_NUM_0, 1));
    if (xTaskCreate(task, "pangu", 24576, NULL, 2, NULL) != pdPASS)
        send_line("FAIL task");
}
