/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * ESP32 side of the i-mode adaptor: imode_port.h on FreeRTOS, and the task which processes the port commands.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include "sdkconfig.h"
#include "bluetooth/pan.h"
#include "imode.h"
#include "imode_dev.h"
#include "imode_port.h"

#define HTTP_TASK_STACK 6144
/* Core 1 can't notify a task, so a timer looks for new commands. The driver sends one per vblank. */
#define POLL_INTERVAL_US 2000
/* Port of the replacement server on the gateway of the PAN link */
#define GATEWAY_PORT 8080

struct thread_start {
    void (*fn)(void *arg);
    void *arg;
};

static TaskHandle_t imode_task_hdl;

void imode_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

void imode_sleep_ms(uint32_t ms) {
    vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1);
}

static void thread_trampoline(void *param) {
    struct thread_start start = *(struct thread_start *)param;
    free(param);
    start.fn(start.arg);
    vTaskDelete(NULL);
}

int imode_thread_start(void (*fn)(void *arg), void *arg) {
    struct thread_start *start = malloc(sizeof(*start));
    if (!start) {
        return -1;
    }
    start->fn = fn;
    start->arg = arg;
    if (xTaskCreatePinnedToCore(thread_trampoline, "imode_http", HTTP_TASK_STACK, start, 5, NULL, 0) != pdPASS) {
        free(start);
        return -1;
    }
    return 0;
}

bool imode_default_host(char *buf, size_t size) {
    /* Also with a configured host, the PAN link has to be up first. */
    char gateway[16];
    if (!bt_pan_get_gateway(gateway, sizeof(gateway))) {
        return false;
    }

    if (CONFIG_BLUERETRO_IMODE_HOST[0]) {
        snprintf(buf, size, "%s", CONFIG_BLUERETRO_IMODE_HOST);
    }
    else {
        snprintf(buf, size, "%s:%d", gateway, GATEWAY_PORT);
    }
    return true;
}

void imode_network_request(void) {
    bt_pan_request_connect();
}

static void poll_timer_cb(void *arg) {
    if (imode_shared.cmd_wr != imode_shared.cmd_rd) {
        xTaskNotifyGive(imode_task_hdl);
    }
}

static void imode_task(void *param) {
    while (1) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        imode_dev_process();
    }
}

void imode_init(void) {
    imode_dev_init();
    xTaskCreatePinnedToCore(imode_task, "imode_task", 4096, NULL, 6, &imode_task_hdl, 0);

    const esp_timer_create_args_t timer_args = {
        .callback = poll_timer_cb,
        .name = "imode_poll",
    };
    esp_timer_handle_t timer;
    if (esp_timer_create(&timer_args, &timer) == ESP_OK) {
        esp_timer_start_periodic(timer, POLL_INTERVAL_US);
    }
    printf("# i-mode adaptor\n");
}
