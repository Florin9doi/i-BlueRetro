/*
 * SPDX-License-Identifier: GPL-3.0+
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_event.h>
#include <esp_netif.h>
#include "sdkconfig.h"
#include "host.h"
#include "hci.h"
#include "l2cap.h"
#include "pan.h"
#include "system/fs.h"
#include "adapter/config.h"

/* BNEP packet types (bit 7: an extension header follows) */
#define BNEP_GENERAL_ETHERNET 0x00
#define BNEP_CONTROL 0x01
#define BNEP_COMPRESSED_ETHERNET 0x02
#define BNEP_COMPRESSED_SRC_ONLY 0x03
#define BNEP_COMPRESSED_DST_ONLY 0x04
#define BNEP_TYPE_MASK 0x7f
#define BNEP_EXT_FLAG 0x80

/* BNEP control types */
#define BNEP_CMD_NOT_UNDERSTOOD 0x00
#define BNEP_SETUP_CONN_REQ 0x01
#define BNEP_SETUP_CONN_RSP 0x02
#define BNEP_FILTER_NET_TYPE_SET 0x03
#define BNEP_FILTER_NET_TYPE_RSP 0x04
#define BNEP_FILTER_MULTI_ADDR_SET 0x05
#define BNEP_FILTER_MULTI_ADDR_RSP 0x06

#define UUID_PANU 0x1115
#define UUID_NAP 0x1116

#define ETH_HDR_SIZE 14
#define ETH_MAX_FRAME 1514

/* Payload of one HCI ACL packet. The controller takes 1021 bytes, the ring buffer of the host somewhat more. */
#define ACL_CHUNK 960

/* Scid of the BNEP channel, the other devices use their index in the low bits. */
#define PAN_DEV_ID BT_MAX_DEV
#define PAN_BNEP_CHAN 0x00A0

/* Between connection attempts while the NAP can't be reached */
#define RETRY_MS 30000
/* After boot, until the HCI is configured */
#define START_DELAY_MS 5000
/* A PC connected to BlueRetro: time it gets to pair before BlueRetro authenticates itself */
#define INCOMING_AUTH_MS 10000
/* After the PC paired: time it gets to start the encryption itself */
#define INCOMING_ENCRYPT_MS 1000
#define ENCRYPT_TRIES 3

enum pan_state {
    PAN_IDLE,
    PAN_CONNECTING, /* paging, pairing, L2CAP */
    PAN_SETUP,      /* BNEP setup request sent */
    PAN_CONNECTED,
};

static struct bt_dev pan_dev;
static uint8_t nap_bdaddr[6]; /* HCI order (little endian) */
static bool nap_valid;
static volatile enum pan_state state = PAN_IDLE;
static volatile bool connect_requested;
static TickType_t last_attempt;
static bool attempted;

/* Connection started by the NAP (pairing from the PC) */
static bool incoming;
static bool acl_up;
static bool paired;    /* link key received on this connection */
static bool encrypted;
static uint8_t encrypt_tries;
static TickType_t step_time;

/* The periodic inquiry (for new controllers) makes paging fail, it is paused while connecting. */
static bool inquiry_paused;

static uint8_t local_mac[6];
static uint8_t remote_mac[6];

static esp_netif_t *pan_netif;
static esp_netif_driver_base_t pan_glue;
static SemaphoreHandle_t tx_mutex;
static uint8_t tx_buf[1 + 4 + 4 + ACL_CHUNK]; /* H4, ACL and L2CAP headers, data */

static void bdaddr_to_mac(const uint8_t *bdaddr, uint8_t *mac) {
    for (uint32_t i = 0; i < 6; i++) {
        mac[i] = bdaddr[5 - i];
    }
}

/* Parses "AA:BB:CC:DD:EE:FF" into HCI order. */
static bool parse_bdaddr(const char *str, uint8_t *bdaddr) {
    unsigned int b[6];
    if (sscanf(str, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (uint32_t i = 0; i < 6; i++) {
        bdaddr[5 - i] = (uint8_t)b[i];
    }
    return true;
}

/* Sends one L2CAP frame on the BNEP channel, split in ACL packets. hdr is put in front of data. */
static void send_l2cap(const uint8_t *hdr, uint32_t hdr_len, const uint8_t *data, uint32_t data_len) {
    const uint32_t total = hdr_len + data_len;
    uint32_t offset = 0; /* in hdr + data */

    if (state < PAN_SETUP) {
        return;
    }

    xSemaphoreTake(tx_mutex, portMAX_DELAY);
    for (bool first = true; first || offset < total; first = false) {
        uint32_t pos = 0;
        uint32_t room = ACL_CHUNK;
        tx_buf[pos++] = BT_HCI_H4_TYPE_ACL;
        const uint32_t acl_hdr = pos;
        pos += 4;
        if (first) {
            tx_buf[pos++] = (uint8_t)total;
            tx_buf[pos++] = (uint8_t)(total >> 8);
            tx_buf[pos++] = (uint8_t)pan_dev.bnep_chan.dcid;
            tx_buf[pos++] = (uint8_t)(pan_dev.bnep_chan.dcid >> 8);
            room -= 4;
        }
        while (room && offset < total) {
            uint32_t n;
            if (offset < hdr_len) {
                n = hdr_len - offset;
                if (n > room) {
                    n = room;
                }
                memcpy(tx_buf + pos, hdr + offset, n);
            }
            else {
                n = total - offset;
                if (n > room) {
                    n = room;
                }
                memcpy(tx_buf + pos, data + (offset - hdr_len), n);
            }
            pos += n;
            offset += n;
            room -= n;
        }
        const uint16_t handle = bt_acl_handle_pack(pan_dev.acl_handle, first ? BT_ACL_START : BT_ACL_CONT);
        const uint16_t acl_len = (uint16_t)(pos - acl_hdr - 4);
        tx_buf[acl_hdr] = (uint8_t)handle;
        tx_buf[acl_hdr + 1] = (uint8_t)(handle >> 8);
        tx_buf[acl_hdr + 2] = (uint8_t)acl_len;
        tx_buf[acl_hdr + 3] = (uint8_t)(acl_len >> 8);
        bt_host_txq_add(tx_buf, pos);
    }
    xSemaphoreGive(tx_mutex);
}

static void send_control(const uint8_t *data, uint32_t len) {
    send_l2cap(data, len, NULL, 0);
}

/* Netif glue */

static esp_err_t pan_transmit(void *h, void *buffer, size_t len) {
    const uint8_t *frame = buffer;
    uint8_t hdr[1 + 6 + 6 + 2];
    uint32_t hdr_len = 0;

    if (state != PAN_CONNECTED || len < ETH_HDR_SIZE || len > ETH_MAX_FRAME) {
        return ESP_FAIL;
    }

    const bool to_nap = memcmp(frame, remote_mac, 6) == 0;
    const bool from_us = memcmp(frame + 6, local_mac, 6) == 0;
    if (to_nap && from_us) {
        hdr[hdr_len++] = BNEP_COMPRESSED_ETHERNET;
    }
    else if (from_us) {
        hdr[hdr_len++] = BNEP_COMPRESSED_DST_ONLY;
        memcpy(hdr + hdr_len, frame, 6);
        hdr_len += 6;
    }
    else {
        hdr[hdr_len++] = BNEP_GENERAL_ETHERNET;
        memcpy(hdr + hdr_len, frame, 12);
        hdr_len += 12;
    }
    memcpy(hdr + hdr_len, frame + 12, 2); /* protocol type */
    hdr_len += 2;

    send_l2cap(hdr, hdr_len, frame + ETH_HDR_SIZE, len - ETH_HDR_SIZE);
    return ESP_OK;
}

static void pan_free_rx(void *h, void *buffer) {
    free(buffer);
}

static esp_err_t pan_post_attach(esp_netif_t *netif, void *args) {
    esp_netif_driver_base_t *glue = args;
    const esp_netif_driver_ifconfig_t ifconfig = {
        .handle = glue,
        .transmit = pan_transmit,
        .driver_free_rx_buffer = pan_free_rx,
    };
    glue->netif = netif;
    return esp_netif_set_driver_config(netif, &ifconfig);
}

static void got_ip_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    const ip_event_got_ip_t *event = data;
    if (event->esp_netif != pan_netif) {
        return;
    }
    printf("# PAN: IP " IPSTR ", gateway " IPSTR "\n", IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.gw));
}

static void netif_up(void) {
    esp_netif_set_mac(pan_netif, local_mac);
    esp_netif_action_start(pan_netif, NULL, 0, NULL);
    esp_netif_action_connected(pan_netif, NULL, 0, NULL);
}

static void netif_down(void) {
    esp_netif_action_disconnected(pan_netif, NULL, 0, NULL);
    esp_netif_action_stop(pan_netif, NULL, 0, NULL);
}

/* Connection */

static void reset_dev(void) {
    memset(&pan_dev, 0, sizeof(pan_dev));
    pan_dev.ids.id = PAN_DEV_ID;
    pan_dev.ids.out_idx = -1;
    pan_dev.ids.type = BT_NONE;
    pan_dev.bnep_chan.scid = PAN_BNEP_CHAN | PAN_DEV_ID;
}

static void print_bdaddr(const char *text, const uint8_t *bdaddr) {
    printf("# PAN: %s %02X:%02X:%02X:%02X:%02X:%02X\n", text, bdaddr[5], bdaddr[4], bdaddr[3], bdaddr[2], bdaddr[1],
        bdaddr[0]);
}

static void set_nap(const uint8_t *bdaddr) {
    memcpy(nap_bdaddr, bdaddr, sizeof(nap_bdaddr));
    bdaddr_to_mac(nap_bdaddr, remote_mac);
    nap_valid = true;
}

static bool load_nap(void) {
    uint8_t bdaddr[6];
    FILE *file = fopen(PAN_NAP_FILE, "rb");
    if (file == NULL) {
        return false;
    }
    const bool ok = fread(bdaddr, sizeof(bdaddr), 1, file) == 1;
    fclose(file);
    if (ok) {
        set_nap(bdaddr);
    }
    return ok;
}

static void store_nap(const uint8_t *bdaddr) {
    FILE *file = fopen(PAN_NAP_FILE, "wb");
    if (file == NULL) {
        printf("# PAN: can't write %s\n", PAN_NAP_FILE);
        return;
    }
    fwrite(bdaddr, 6, 1, file);
    fclose(file);
}

static void pause_inquiry(void) {
    if (bt_hci_get_inquiry()) {
        bt_hci_stop_inquiry();
        inquiry_paused = true;
    }
}

static void resume_inquiry(void) {
    struct bt_dev *device;
    if (inquiry_paused) {
        inquiry_paused = false;
        if (config.global_cfg.inquiry_mode == INQ_AUTO && bt_host_get_active_dev(&device) == BT_NONE) {
            bt_hci_start_inquiry();
        }
    }
}

static void clear_conn_flags(void) {
    incoming = false;
    acl_up = false;
    paired = false;
    encrypted = false;
    encrypt_tries = 0;
}

static void connection_lost(void) {
    const enum pan_state old = state;
    state = PAN_IDLE;
    clear_conn_flags();
    resume_inquiry();
    if (old == PAN_CONNECTED) {
        printf("# PAN: disconnected\n");
        netif_down();
    }
    reset_dev();
}

void bt_pan_init(void) {
    uint8_t bdaddr[6];
    if (parse_bdaddr(CONFIG_BLUERETRO_IMODE_PAN_BDADDR, bdaddr)) {
        set_nap(bdaddr);
        print_bdaddr("NAP from the build configuration:", nap_bdaddr);
    }
    else if (load_nap()) {
        print_bdaddr("paired with", nap_bdaddr);
    }
    else {
        printf("# PAN: not paired, pair \"%s\" from the Bluetooth settings of the PC\n", BT_PAN_DEVICE_NAME);
    }
    reset_dev();

    tx_mutex = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.if_key = "PAN";
    base.if_desc = "bt-pan";
    esp_netif_config_t cfg = {
        .base = &base,
        .driver = NULL,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };
    pan_netif = esp_netif_new(&cfg);
    pan_glue.post_attach = pan_post_attach;
    ESP_ERROR_CHECK(esp_netif_attach(pan_netif, &pan_glue));
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, got_ip_handler, NULL);

    /* Connect at once, so that the network is up when a game needs it. */
    connect_requested = true;
}

void bt_pan_request_connect(void) {
    connect_requested = true;
}

/* Pairing started by the PC: authenticates or encrypts if the PC doesn't. */
static void poll_incoming(TickType_t now) {
    if (!acl_up || encrypted || state != PAN_CONNECTING) {
        return;
    }
    if (!paired && (now - step_time) >= pdMS_TO_TICKS(INCOMING_AUTH_MS)) {
        /* Connected without pairing (paired before): authenticate with the stored key. */
        paired = true;
        step_time = now;
        bt_hci_auth_requested(&pan_dev);
    }
    else if (paired && (now - step_time) >= pdMS_TO_TICKS(INCOMING_ENCRYPT_MS)) {
        if (encrypt_tries >= ENCRYPT_TRIES) {
            printf("# PAN: encryption not possible\n");
            bt_hci_disconnect(&pan_dev);
            encrypt_tries = 0;
            return;
        }
        encrypt_tries++;
        step_time = now;
        bt_hci_set_encrypt(&pan_dev);
    }
}

void bt_pan_poll(void) {
    const TickType_t now = xTaskGetTickCount();
    if (incoming) {
        poll_incoming(now);
        return;
    }
    if (!nap_valid || state != PAN_IDLE || !connect_requested || now < pdMS_TO_TICKS(START_DELAY_MS)) {
        return;
    }
    if (attempted && (now - last_attempt) < pdMS_TO_TICKS(RETRY_MS)) {
        return;
    }

    attempted = true;
    last_attempt = now;
    reset_dev();
    clear_conn_flags();
    memcpy(pan_dev.remote_bdaddr, nap_bdaddr, sizeof(nap_bdaddr));
    atomic_set_bit(&pan_dev.flags, BT_DEV_DEVICE_FOUND);
    atomic_set_bit(&pan_dev.flags, BT_DEV_PAN);
    state = PAN_CONNECTING;
    print_bdaddr("connecting to", nap_bdaddr);
    pause_inquiry();
    bt_hci_connect(pan_dev.remote_bdaddr);
}

struct bt_dev *bt_pan_get_dev(void) {
    return atomic_test_bit(&pan_dev.flags, BT_DEV_DEVICE_FOUND) ? &pan_dev : NULL;
}

bool bt_pan_is_dev(const struct bt_dev *device) {
    return device == &pan_dev;
}

bool bt_pan_get_gateway(char *buf, size_t size) {
    esp_netif_ip_info_t info;
    if (state != PAN_CONNECTED || esp_netif_get_ip_info(pan_netif, &info) != ESP_OK || info.ip.addr == 0
            || info.gw.addr == 0) {
        return false;
    }
    snprintf(buf, size, IPSTR, IP2STR(&info.gw));
    return true;
}

bool bt_pan_conn_request(const uint8_t *bdaddr, const uint8_t *dev_class) {
    const uint8_t major = dev_class[1] & 0x1f;
    if (major == 0x05) { /* peripheral: a controller */
        return false;
    }
    if (state != PAN_IDLE) {
        /* Busy with the NAP: the request times out. */
        print_bdaddr("busy, ignoring the connection from", bdaddr);
        return true;
    }
    reset_dev();
    clear_conn_flags();
    memcpy(pan_dev.remote_bdaddr, bdaddr, sizeof(pan_dev.remote_bdaddr));
    atomic_set_bit(&pan_dev.flags, BT_DEV_DEVICE_FOUND);
    atomic_set_bit(&pan_dev.flags, BT_DEV_PAN);
    incoming = true;
    state = PAN_CONNECTING;
    print_bdaddr("connection from", bdaddr);
    bt_hci_accept_conn_slave(bdaddr);
    return true;
}

void bt_pan_conn_complete(struct bt_dev *device, uint8_t status, uint16_t handle) {
    if (status) {
        printf("# PAN: connection failed: 0x%02X, retrying in %d s\n", status, RETRY_MS / 1000);
        connection_lost();
        return;
    }
    device->acl_handle = handle;
    if (incoming) {
        /* The PC pairs, bt_pan_poll steps in if it doesn't. */
        acl_up = true;
        step_time = xTaskGetTickCount();
        return;
    }
    bt_hci_auth_requested(device);
}

void bt_pan_link_key(struct bt_dev *device) {
    paired = true;
    step_time = xTaskGetTickCount();
    if (!nap_valid || memcmp(nap_bdaddr, device->remote_bdaddr, sizeof(nap_bdaddr)) != 0) {
        set_nap(device->remote_bdaddr);
        store_nap(nap_bdaddr);
        print_bdaddr("paired with", nap_bdaddr);
    }
}

void bt_pan_auth_complete(struct bt_dev *device, uint8_t status) {
    if (status) {
        printf("# PAN: pairing failed: 0x%02X\n", status);
        bt_hci_disconnect(device);
        return;
    }
    bt_hci_set_encrypt(device);
}

void bt_pan_encrypt_change(struct bt_dev *device, uint8_t status) {
    if (status && incoming) {
        /* Probably a collision with the PC starting it too, bt_pan_poll tries again. */
        printf("# PAN: encryption failed: 0x%02X\n", status);
        step_time = xTaskGetTickCount();
        return;
    }
    if (status) {
        printf("# PAN: encryption failed: 0x%02X\n", status);
        bt_hci_disconnect(device);
        return;
    }
    encrypted = true;
    if (state == PAN_CONNECTING && !device->bnep_chan.dcid) {
        bt_l2cap_cmd_bnep_conn_req(device);
    }
}

void bt_pan_disconnected(struct bt_dev *device) {
    connection_lost();
}

void bt_pan_l2cap_ready(struct bt_dev *device) {
    static const uint8_t setup[] = {BNEP_CONTROL, BNEP_SETUP_CONN_REQ, 2, UUID_NAP >> 8, UUID_NAP & 0xff,
        UUID_PANU >> 8, UUID_PANU & 0xff};
    uint8_t bdaddr[6];

    bt_hci_get_local_bdaddr(bdaddr);
    bdaddr_to_mac(bdaddr, local_mac);
    state = PAN_SETUP;
    send_control(setup, sizeof(setup));
}

void bt_pan_l2cap_closed(struct bt_dev *device) {
    bt_hci_disconnect(device);
}

/* BNEP */

static void handle_control(const uint8_t *data, uint32_t len) {
    if (len < 1) {
        return;
    }

    switch (data[0]) {
        case BNEP_SETUP_CONN_RSP:
        {
            const uint16_t code = (len >= 3) ? ((data[1] << 8) | data[2]) : 0xffff;
            if (code != 0) {
                printf("# PAN: BNEP setup refused: 0x%04X\n", code);
                bt_hci_disconnect(&pan_dev);
                break;
            }
            if (state == PAN_SETUP) {
                state = PAN_CONNECTED;
                resume_inquiry();
                printf("# PAN: connected, starting DHCP\n");
                netif_up();
            }
            break;
        }
        case BNEP_SETUP_CONN_REQ:
        {
            const uint8_t rsp[] = {BNEP_CONTROL, BNEP_SETUP_CONN_RSP, 0x00, 0x00};
            send_control(rsp, sizeof(rsp));
            break;
        }
        case BNEP_FILTER_NET_TYPE_SET:
        {
            const uint8_t rsp[] = {BNEP_CONTROL, BNEP_FILTER_NET_TYPE_RSP, 0x00, 0x00};
            send_control(rsp, sizeof(rsp));
            break;
        }
        case BNEP_FILTER_MULTI_ADDR_SET:
        {
            const uint8_t rsp[] = {BNEP_CONTROL, BNEP_FILTER_MULTI_ADDR_RSP, 0x00, 0x00};
            send_control(rsp, sizeof(rsp));
            break;
        }
        case BNEP_CMD_NOT_UNDERSTOOD:
        case BNEP_FILTER_NET_TYPE_RSP:
        case BNEP_FILTER_MULTI_ADDR_RSP:
            break;
        default:
        {
            const uint8_t rsp[] = {BNEP_CONTROL, BNEP_CMD_NOT_UNDERSTOOD, data[0]};
            send_control(rsp, sizeof(rsp));
            break;
        }
    }
}

void bt_pan_rx(struct bt_dev *device, const uint8_t *data, uint32_t len) {
    uint8_t dst[6], src[6];
    uint32_t pos = 1;

    if (len < 1) {
        return;
    }

    const uint8_t type = data[0] & BNEP_TYPE_MASK;
    switch (type) {
        case BNEP_CONTROL:
            handle_control(data + 1, len - 1);
            return;
        case BNEP_GENERAL_ETHERNET:
            if (len < pos + 14) {
                return;
            }
            memcpy(dst, data + pos, 6);
            memcpy(src, data + pos + 6, 6);
            pos += 12;
            break;
        case BNEP_COMPRESSED_ETHERNET:
            memcpy(dst, local_mac, 6);
            memcpy(src, remote_mac, 6);
            break;
        case BNEP_COMPRESSED_SRC_ONLY:
            if (len < pos + 8) {
                return;
            }
            memcpy(dst, local_mac, 6);
            memcpy(src, data + pos, 6);
            pos += 6;
            break;
        case BNEP_COMPRESSED_DST_ONLY:
            if (len < pos + 8) {
                return;
            }
            memcpy(dst, data + pos, 6);
            memcpy(src, remote_mac, 6);
            pos += 6;
            break;
        default:
            return;
    }

    if (len < pos + 2 || state != PAN_CONNECTED) {
        return;
    }
    const uint8_t *proto = data + pos;
    pos += 2;

    /* Extension headers: type (bit 7: another one follows), length, data */
    bool ext = (data[0] & BNEP_EXT_FLAG) != 0;
    while (ext) {
        if (len < pos + 2) {
            return;
        }
        ext = (data[pos] & BNEP_EXT_FLAG) != 0;
        pos += 2 + data[pos + 1];
    }
    if (pos > len) {
        return;
    }

    const uint32_t payload_len = len - pos;
    if (ETH_HDR_SIZE + payload_len > ETH_MAX_FRAME) {
        return;
    }
    uint8_t *frame = malloc(ETH_HDR_SIZE + payload_len);
    if (!frame) {
        return;
    }
    memcpy(frame, dst, 6);
    memcpy(frame + 6, src, 6);
    memcpy(frame + 12, proto, 2);
    memcpy(frame + ETH_HDR_SIZE, data + pos, payload_len);
    /* Freed by pan_free_rx, also on errors */
    esp_netif_receive(pan_netif, frame, ETH_HDR_SIZE + payload_len, frame);
}
