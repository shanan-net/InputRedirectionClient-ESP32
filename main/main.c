#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <string.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include "usb/usb_host.h"

#include "input_mapping.h"

#define USB_CLIENT_EVENT_QUEUE_SIZE 5
#define XINPUT_INTERFACE_CLASS     0xFF
#define XINPUT_INTERFACE_SUBCLASS  0x5D
#define XINPUT_INTERFACE_PROTOCOL  0x01
#define USB_DESC_TYPE_INTERFACE    0x04
#define USB_DESC_TYPE_ENDPOINT     0x05
#define USB_EP_ATTR_INTERRUPT      0x03
#define USB_EP_DIR_IN              0x80
#define XINPUT_REPORT_MIN_SIZE     14
#define IR_UDP_PORT                4950
#define IR_SEND_PERIOD_MS          50
#define AP_SSID                    "3DS-Input-Bridge"
#define AP_PASSWORD                "3dsinput"
/* 2.4 GHz non-overlapping Wi-Fi channels commonly supported by 3DS: 1, 6, 11. */
#define AP_CHANNEL                 1
#define DNS_SERVER_PORT            53
#define HTTP_SERVER_PORT           80
#define NINTENDO_CHECK_HOST        "conntest.nintendowifi.net"

typedef struct {
	uint16_t buttons;
	uint8_t left_trigger;
	uint8_t right_trigger;
	int16_t left_x;
	int16_t left_y;
	int16_t right_x;
	int16_t right_y;
} gamepad_state_t;

static const char *TAG = "xinput_host";
static portMUX_TYPE s_gamepad_lock = portMUX_INITIALIZER_UNLOCKED;
static gamepad_state_t s_gamepad_state;
static uint32_t s_3ds_ip_addr;

static usb_host_client_handle_t s_client;
static usb_device_handle_t s_device;
static usb_transfer_t *s_input_transfer;
static uint8_t s_interface_number;
static uint8_t s_input_endpoint;
static bool s_interface_claimed;
static bool s_device_gone;
static uint8_t s_previous_report[64];
static size_t s_previous_report_length;

static int16_t read_le_i16(const uint8_t *data)
{
	return (int16_t)((uint16_t)data[0] | ((uint16_t)data[1] << 8));
}

static void write_le_u32(uint8_t *data, uint32_t value)
{
	data[0] = (uint8_t)value;
	data[1] = (uint8_t)(value >> 8);
	data[2] = (uint8_t)(value >> 16);
	data[3] = (uint8_t)(value >> 24);
}

static int32_t clamp_axis(int32_t value, int32_t minimum, int32_t maximum)
{
	if (value < minimum) {
		return minimum;
	}
	if (value > maximum) {
		return maximum;
	}
	return value;
}

static void publish_gamepad_report(const uint8_t *data)
{
	const gamepad_state_t state = {
		.buttons = (uint16_t)data[2] | ((uint16_t)data[3] << 8),
		.left_trigger = data[4],
		.right_trigger = data[5],
		.left_x = read_le_i16(&data[6]),
		.left_y = read_le_i16(&data[8]),
		.right_x = read_le_i16(&data[10]),
		.right_y = read_le_i16(&data[12]),
	};
	portENTER_CRITICAL(&s_gamepad_lock);
	s_gamepad_state = state;
	portEXIT_CRITICAL(&s_gamepad_lock);
}

static void clear_gamepad_state(void)
{
	portENTER_CRITICAL(&s_gamepad_lock);
	memset(&s_gamepad_state, 0, sizeof(s_gamepad_state));
	portEXIT_CRITICAL(&s_gamepad_lock);
}

/* Match InputRedirectionClient-Qt's five little-endian u32 fields. */
static void encode_input_redirection_frame(const gamepad_state_t *state, uint8_t frame[20])
{
	const uint16_t xbox = state->buttons;
	uint32_t hid_pad = 0x0fff;
	for (size_t i = 0; i < sizeof(INPUT_BUTTON_MAPPINGS) / sizeof(INPUT_BUTTON_MAPPINGS[0]); i++) {
		if ((xbox & INPUT_BUTTON_MAPPINGS[i].xinput_mask) != 0) {
			hid_pad &= ~(1U << INPUT_BUTTON_MAPPINGS[i].redirection_bit);
		}
	}

	/* XInput positive Y points down; the Qt client's normalized Y points up. */
	uint32_t circle_pad = 0x007ff7ff;
	if (state->left_x != 0 || state->left_y != 0) {
		int32_t circle_x = (int32_t)state->left_x * 0x5d0 / 32768 + 0x800;
		int32_t circle_y = -(int32_t)state->left_y * 0x5d0 / 32768 + 0x800;
		circle_x = clamp_axis(circle_x, 0, 0xfff);
		circle_y = clamp_axis(circle_y, 0, 0xfff);
		circle_pad = ((uint32_t)circle_y << 12) | (uint32_t)circle_x;
	}

	/* QtGamepad rotates the C-stick axes by 45 degrees for the 3DS. */
	int32_t right_x = (int32_t)state->right_x * 127 / 32768;
	int32_t right_y = -(int32_t)state->right_y * 127 / 32768;
	int32_t cstick_x = 181 * (right_x + right_y) / 256 + 0x80;
	int32_t cstick_y = 181 * (right_y - right_x) / 256 + 0x80;
	cstick_x = clamp_axis(cstick_x, 0, 0xff);
	cstick_y = clamp_axis(cstick_y, 0, 0xff);
	uint32_t ir_buttons = 0;
	if (state->right_trigger >= INPUT_TRIGGER_THRESHOLD) { /* ZR */
		ir_buttons |= 1U << REDIRECTION_BUTTON_ZR_BIT;
	}
	if (state->left_trigger >= INPUT_TRIGGER_THRESHOLD) { /* ZL */
		ir_buttons |= 1U << REDIRECTION_BUTTON_ZL_BIT;
	}
	uint32_t cstick = ((uint32_t)cstick_y << 24) | ((uint32_t)cstick_x << 16) |
					(ir_buttons << 8) | 0x81;
	uint32_t interface_buttons = 0;
	if ((xbox & INPUT_HOME_BUTTON_MASK) != 0) {
		interface_buttons |= 1U << REDIRECTION_INTERFACE_HOME_BIT;
	}

	write_le_u32(&frame[0], hid_pad);
	write_le_u32(&frame[4], 0x02000000); /* Touch released. */
	write_le_u32(&frame[8], circle_pad);
	write_le_u32(&frame[12], cstick);
	write_le_u32(&frame[16], interface_buttons); /* HOME; POWER remains released. */
}

static void input_redirection_task(void *arg)
{
	(void)arg;
	const int socket_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
	if (socket_fd < 0) {
		ESP_LOGE(TAG, "创建 Input Redirection UDP socket 失败");
		vTaskDelete(NULL);
		return;
	}
	struct sockaddr_in destination = {
		.sin_family = AF_INET,
		.sin_port = htons(IR_UDP_PORT),
	};
	ESP_LOGI(TAG, "等待 3DS 获取 DHCP 地址，准备单播 UDP:%u 输入帧", IR_UDP_PORT);
	uint8_t frame[20];
	uint8_t previous_frame[20] = {0};
	bool previous_frame_valid = false;
	while (true) {
		uint32_t target_ip;
		portENTER_CRITICAL(&s_gamepad_lock);
		target_ip = s_3ds_ip_addr;
		portEXIT_CRITICAL(&s_gamepad_lock);
		if (target_ip == 0) {
			vTaskDelay(pdMS_TO_TICKS(IR_SEND_PERIOD_MS));
			continue;
		}
		destination.sin_addr.s_addr = target_ip;
		gamepad_state_t state;
		portENTER_CRITICAL(&s_gamepad_lock);
		state = s_gamepad_state;
		portEXIT_CRITICAL(&s_gamepad_lock);
		encode_input_redirection_frame(&state, frame);
		int sent = sendto(socket_fd, frame, sizeof(frame), 0,
					  (const struct sockaddr *)&destination, sizeof(destination));
		if (sent != sizeof(frame)) {
			ESP_LOGW(TAG, "发送 Input Redirection UDP 帧失败，返回值=%d", sent);
		} else if (!previous_frame_valid || memcmp(frame, previous_frame, sizeof(frame)) != 0) {
			esp_ip4_addr_t target_addr = {.addr = target_ip};
			uint32_t hid_pad = (uint32_t)frame[0] | ((uint32_t)frame[1] << 8) |
							   ((uint32_t)frame[2] << 16) | ((uint32_t)frame[3] << 24);
			ESP_LOGI(TAG, "InputRedirection TX -> " IPSTR ":%u, 20 bytes, HID=0x%03" PRIX32
					 " IR(Byte13)=0x%02X LT=%u RT=%u",
					 IP2STR(&target_addr), IR_UDP_PORT, hid_pad, frame[13],
					 state.left_trigger, state.right_trigger);
			memcpy(previous_frame, frame, sizeof(previous_frame));
			previous_frame_valid = true;
		}
		vTaskDelay(pdMS_TO_TICKS(IR_SEND_PERIOD_MS));
	}
}

static uint16_t read_be_u16(const uint8_t *data)
{
	return ((uint16_t)data[0] << 8) | data[1];
}

static void write_be_u16(uint8_t *data, uint16_t value)
{
	data[0] = (uint8_t)(value >> 8);
	data[1] = (uint8_t)value;
}

static bool is_local_probe_host(const char *name)
{
	return strcmp(name, NINTENDO_CHECK_HOST) == 0 ||
		   strcmp(name, "nncs1.app.nintendowifi.net") == 0 ||
		   strcmp(name, "nncs2.app.nintendowifi.net") == 0;
}

static void dns_server_task(void *arg)
{
	(void)arg;
	int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
	if (fd < 0) {
		ESP_LOGE(TAG, "创建本地 DNS socket 失败");
		vTaskDelete(NULL);
		return;
	}
	const struct sockaddr_in bind_addr = {
		.sin_family = AF_INET,
		.sin_port = htons(DNS_SERVER_PORT),
		.sin_addr.s_addr = htonl(INADDR_ANY),
	};
	if (bind(fd, (const struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
		ESP_LOGE(TAG, "绑定本地 DNS 53 端口失败");
		close(fd);
		vTaskDelete(NULL);
		return;
	}
	ESP_LOGI(TAG, "本地 DNS 已启动，Nintendo 检测域名指向 192.168.4.1");
	uint8_t packet[512];
	while (true) {
		struct sockaddr_in client_addr;
		socklen_t client_len = sizeof(client_addr);
		int length = recvfrom(fd, packet, sizeof(packet), 0,
							 (struct sockaddr *)&client_addr, &client_len);
		if (length < 17 || (packet[2] & 0x80) != 0 || read_be_u16(&packet[4]) != 1) {
			continue;
		}

		char hostname[128];
		size_t name_len = 0;
		size_t offset = 12;
		bool valid_name = true;
		while (offset < (size_t)length && packet[offset] != 0) {
			uint8_t label_len = packet[offset++];
			if ((label_len & 0xc0) != 0 || label_len > 63 ||
					!label_len || offset + label_len > (size_t)length ||
					name_len + label_len + 1 >= sizeof(hostname)) {
				valid_name = false;
				break;
			}
			for (uint8_t i = 0; i < label_len; i++) {
				hostname[name_len++] = (char)tolower((unsigned char)packet[offset++]);
			}
			hostname[name_len++] = '.';
		}
		if (!valid_name || offset >= (size_t)length || name_len == 0) {
			continue;
		}
		hostname[--name_len] = '\0';
		offset++;
		if (offset + 4 > (size_t)length) {
			continue;
		}
		const bool answer_a = read_be_u16(&packet[offset]) == 1 &&
						  read_be_u16(&packet[offset + 2]) == 1 &&
						  is_local_probe_host(hostname);
		size_t question_end = offset + 4;
		packet[2] = 0x81;	/* response, recursion desired and available */
		packet[3] = answer_a ? 0x80 : 0x83;	/* NOERROR for mapped A; NXDOMAIN otherwise */
		write_be_u16(&packet[6], answer_a ? 1 : 0);
		write_be_u16(&packet[8], 0);
		write_be_u16(&packet[10], 0);
		size_t response_len = question_end;
		if (answer_a && response_len + 16 <= sizeof(packet)) {
			packet[response_len++] = 0xc0;
			packet[response_len++] = 0x0c;
			write_be_u16(&packet[response_len], 1); response_len += 2;
			write_be_u16(&packet[response_len], 1); response_len += 2;
			packet[response_len++] = 0;
			packet[response_len++] = 0;
			packet[response_len++] = 0;
			packet[response_len++] = 30;	/* TTL */
			write_be_u16(&packet[response_len], 4); response_len += 2;
			packet[response_len++] = 192;
			packet[response_len++] = 168;
			packet[response_len++] = 4;
			packet[response_len++] = 1;
			ESP_LOGI(TAG, "DNS 检测查询 %s -> 192.168.4.1", hostname);
		}
		(void)sendto(fd, packet, response_len, 0,
				 (const struct sockaddr *)&client_addr, client_len);
	}
}

static void http_connection_test_task(void *arg)
{
	(void)arg;
	static const char response[] =
		"HTTP/1.1 200 OK\r\n"
		"X-Organization: Nintendo\r\n"
		"Content-Length: 0\r\n"
		"Connection: close\r\n"
		"Cache-Control: no-store\r\n\r\n";
	int server_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
	if (server_fd < 0) {
		ESP_LOGE(TAG, "创建连接测试 HTTP socket 失败");
		vTaskDelete(NULL);
		return;
	}
	const int reuse_addr = 1;
	(void)setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(reuse_addr));
	const struct sockaddr_in bind_addr = {
		.sin_family = AF_INET,
		.sin_port = htons(HTTP_SERVER_PORT),
		.sin_addr.s_addr = htonl(INADDR_ANY),
	};
	if (bind(server_fd, (const struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0 ||
			listen(server_fd, 2) < 0) {
		ESP_LOGE(TAG, "监听连接测试 HTTP 端口 80 失败");
		close(server_fd);
		vTaskDelete(NULL);
		return;
	}
	ESP_LOGI(TAG, "本地 3DS 连接测试 HTTP 服务已启动");
	while (true) {
		int client_fd = accept(server_fd, NULL, NULL);
		if (client_fd < 0) {
			continue;
		}
		char request[256];
		(void)recv(client_fd, request, sizeof(request), 0);
		(void)send(client_fd, response, sizeof(response) - 1, 0);
		close(client_fd);
	}
}

static void udp_probe_sink_task(void *arg)
{
	const uint16_t port = (uint16_t)(uintptr_t)arg;
	int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
	if (fd < 0) {
		ESP_LOGE(TAG, "创建 UDP 探测监听器失败，端口=%u", port);
		vTaskDelete(NULL);
		return;
	}
	const struct sockaddr_in bind_addr = {
		.sin_family = AF_INET,
		.sin_port = htons(port),
		.sin_addr.s_addr = htonl(INADDR_ANY),
	};
	if (bind(fd, (const struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
		ESP_LOGE(TAG, "绑定 UDP 探测端口失败：%u", port);
		close(fd);
		vTaskDelete(NULL);
		return;
	}
	ESP_LOGI(TAG, "Nintendo UDP 连通性探测端口 %u 已就绪", port);
	uint8_t packet[64];
	while (true) {
		(void)recvfrom(fd, packet, sizeof(packet), 0, NULL, NULL);
		/* Probe datagrams are intentionally absorbed, matching captive-test behavior. */
	}
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
							   int32_t event_id, void *event_data)
{
	(void)arg;
	(void)event_data;
	if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
		ESP_LOGI(TAG, "3DS/客户端已连接到 AP");
	} else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
		ESP_LOGI(TAG, "Wi-Fi 客户端已断开");
		portENTER_CRITICAL(&s_gamepad_lock);
		s_3ds_ip_addr = 0;
		portEXIT_CRITICAL(&s_gamepad_lock);
	}
}

static void ip_event_handler(void *arg, esp_event_base_t event_base,
							 int32_t event_id, void *event_data)
{
	(void)arg;
	if (event_base == IP_EVENT && event_id == IP_EVENT_AP_STAIPASSIGNED) {
		const ip_event_ap_staipassigned_t *event = event_data;
		portENTER_CRITICAL(&s_gamepad_lock);
		s_3ds_ip_addr = event->ip.addr;
		portEXIT_CRITICAL(&s_gamepad_lock);
		ESP_LOGI(TAG, "AP DHCP 分配客户端 IP：" IPSTR "; Input Redirection 将单播至该地址",
				 IP2STR(&event->ip));
	}
}

static esp_err_t start_wifi_access_point(void)
{
	esp_err_t err = nvs_flash_init();
	if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
		ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "擦除 NVS 失败");
		err = nvs_flash_init();
	}
	ESP_RETURN_ON_ERROR(err, TAG, "初始化 NVS 失败");
	ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "初始化网络接口失败");
	ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "创建默认事件循环失败");
	esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
	if (ap_netif == NULL) {
		return ESP_FAIL;
	}
	/* DHCP gives the 3DS the ESP32 itself as DNS server. */
	esp_netif_dns_info_t dns_info = {0};
	dns_info.ip.type = ESP_IPADDR_TYPE_V4;
	dns_info.ip.u_addr.ip4.addr = inet_addr("192.168.4.1");
	ESP_RETURN_ON_ERROR(esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns_info),
					TAG, "配置 AP DHCP DNS 地址失败");
	ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
												 wifi_event_handler, NULL),
				TAG, "注册 Wi-Fi 事件处理器失败");
	ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED,
											 ip_event_handler, NULL),
				TAG, "注册 DHCP 地址事件处理器失败");
	const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
	ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), TAG, "初始化 Wi-Fi 失败");
	ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "设置 AP 模式失败");
	wifi_config_t ap_config = {
		.ap = {
			.ssid = AP_SSID,
			.password = AP_PASSWORD,
			.ssid_len = sizeof(AP_SSID) - 1,
			.channel = AP_CHANNEL,
			.max_connection = 1,
			.authmode = WIFI_AUTH_WPA2_PSK,
			.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP,
			.beacon_interval = 100,
		},
	};
	ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG,
					"设置 AP 配置失败");
	ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "启动 Wi-Fi AP 失败");
	ESP_LOGI(TAG, "Wi-Fi AP 已启动：SSID=\"%s\" 密码=\"%s\" IP=192.168.4.1",
			 AP_SSID, AP_PASSWORD);
	return ESP_OK;
}

static void print_xinput_report(const uint8_t *data, size_t length)
{
	if (length < XINPUT_REPORT_MIN_SIZE || data[0] != 0x00) {
		ESP_LOGW(TAG, "忽略无法识别的 XInput 报告，长度=%u", (unsigned)length);
		return;
	}

	if (length == s_previous_report_length &&
			memcmp(data, s_previous_report, length) == 0) {
		return;
	}
	size_t copy_length = length < sizeof(s_previous_report) ? length : sizeof(s_previous_report);
	memcpy(s_previous_report, data, copy_length);
	s_previous_report_length = copy_length;
	publish_gamepad_report(data);

	uint16_t buttons = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
	ESP_LOGI(TAG,
			 "buttons=0x%04" PRIX16 " LT=%u RT=%u LX=%" PRId16 " LY=%" PRId16
			 " RX=%" PRId16 " RY=%" PRId16,
			 buttons, data[4], data[5], read_le_i16(&data[6]),
			 read_le_i16(&data[8]), read_le_i16(&data[10]), read_le_i16(&data[12]));
}

static void close_current_device(bool device_removed)
{
	if (s_input_transfer != NULL) {
		usb_host_transfer_free(s_input_transfer);
		s_input_transfer = NULL;
	}

	if (s_device != NULL) {
		if (s_interface_claimed && !device_removed) {
			esp_err_t err = usb_host_interface_release(s_client, s_device, s_interface_number);
			if (err != ESP_OK) {
				ESP_LOGW(TAG, "释放 USB 接口失败: %s", esp_err_to_name(err));
			}
		}
		esp_err_t err = usb_host_device_close(s_client, s_device);
		if (err != ESP_OK) {
			ESP_LOGW(TAG, "关闭 USB 设备失败: %s", esp_err_to_name(err));
		}
	}

	s_device = NULL;
	s_input_transfer = NULL;
	s_interface_claimed = false;
	s_device_gone = false;
	s_previous_report_length = 0;
	clear_gamepad_state();
}

static void input_transfer_cb(usb_transfer_t *transfer)
{
	if (transfer->status == USB_TRANSFER_STATUS_COMPLETED && transfer->actual_num_bytes > 0) {
		print_xinput_report(transfer->data_buffer, (size_t)transfer->actual_num_bytes);
	} else if (transfer->status != USB_TRANSFER_STATUS_COMPLETED &&
			   transfer->status != USB_TRANSFER_STATUS_NO_DEVICE && !s_device_gone) {
		ESP_LOGW(TAG, "输入传输状态=%d", transfer->status);
	}

	if (s_device_gone || transfer->status == USB_TRANSFER_STATUS_NO_DEVICE) {
		close_current_device(true);
		return;
	}

	esp_err_t err = usb_host_transfer_submit(transfer);
	if (err != ESP_OK) {
		ESP_LOGW(TAG, "重新提交输入传输失败: %s", esp_err_to_name(err));
		close_current_device(false);
	}
}

static bool find_xinput_interface(const usb_config_desc_t *config_desc,
								  uint8_t *interface_number,
								  uint8_t *input_endpoint,
								  uint16_t *input_packet_size)
{
	const uint8_t *descriptors = (const uint8_t *)config_desc;
	size_t total_length = config_desc->wTotalLength;
	size_t offset = 0;

	while (offset + 2 <= total_length) {
		uint8_t descriptor_length = descriptors[offset];
		uint8_t descriptor_type = descriptors[offset + 1];
		if (descriptor_length < 2 || offset + descriptor_length > total_length) {
			break;
		}

		if (descriptor_type == USB_DESC_TYPE_INTERFACE && descriptor_length >= 9 &&
				descriptors[offset + 5] == XINPUT_INTERFACE_CLASS &&
				descriptors[offset + 6] == XINPUT_INTERFACE_SUBCLASS &&
				descriptors[offset + 7] == XINPUT_INTERFACE_PROTOCOL) {
			uint8_t candidate_interface = descriptors[offset + 2];
			size_t endpoint_offset = offset + descriptor_length;
			while (endpoint_offset + 2 <= total_length) {
				uint8_t endpoint_length = descriptors[endpoint_offset];
				uint8_t endpoint_type = descriptors[endpoint_offset + 1];
				if (endpoint_length < 2 || endpoint_offset + endpoint_length > total_length ||
						endpoint_type == USB_DESC_TYPE_INTERFACE) {
					break;
				}
				if (endpoint_type == USB_DESC_TYPE_ENDPOINT && endpoint_length >= 7) {
					uint8_t address = descriptors[endpoint_offset + 2];
					uint8_t attributes = descriptors[endpoint_offset + 3] & 0x03;
					uint16_t packet_size = (uint16_t)descriptors[endpoint_offset + 4] |
										   ((uint16_t)descriptors[endpoint_offset + 5] << 8);
					if ((address & USB_EP_DIR_IN) != 0 &&
							attributes == USB_EP_ATTR_INTERRUPT && packet_size > 0) {
						*interface_number = candidate_interface;
						*input_endpoint = address;
						*input_packet_size = packet_size;
						return true;
					}
				}
				endpoint_offset += endpoint_length;
			}
		}
		offset += descriptor_length;
	}
	return false;
}

static void start_xinput_device(uint8_t address)
{
	if (s_device != NULL) {
		ESP_LOGW(TAG, "已有手柄连接，忽略 USB 地址 %u", address);
		return;
	}

	esp_err_t err = usb_host_device_open(s_client, address, &s_device);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "打开 USB 设备失败: %s", esp_err_to_name(err));
		return;
	}

	const usb_device_desc_t *device_desc = NULL;
	if (usb_host_get_device_descriptor(s_device, &device_desc) == ESP_OK) {
		ESP_LOGI(TAG, "USB 设备 VID=%04x PID=%04x",
				 device_desc->idVendor, device_desc->idProduct);
	}

	const usb_config_desc_t *config_desc = NULL;
	err = usb_host_get_active_config_descriptor(s_device, &config_desc);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "读取配置描述符失败: %s", esp_err_to_name(err));
		close_current_device(false);
		return;
	}

	uint16_t input_packet_size = 0;
	if (!find_xinput_interface(config_desc, &s_interface_number, &s_input_endpoint,
							   &input_packet_size)) {
		ESP_LOGI(TAG, "USB 设备不是支持的有线 XInput（Xbox 360）手柄");
		close_current_device(false);
		return;
	}
	if (input_packet_size > sizeof(s_previous_report)) {
		ESP_LOGE(TAG, "XInput 端点包长过大: %u", input_packet_size);
		close_current_device(false);
		return;
	}

	err = usb_host_interface_claim(s_client, s_device, s_interface_number, 0);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "声明 XInput 接口失败: %s", esp_err_to_name(err));
		close_current_device(false);
		return;
	}
	s_interface_claimed = true;

	err = usb_host_transfer_alloc(input_packet_size, 0, &s_input_transfer);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "分配 USB 输入传输失败: %s", esp_err_to_name(err));
		close_current_device(false);
		return;
	}
	s_input_transfer->device_handle = s_device;
	s_input_transfer->bEndpointAddress = s_input_endpoint;
	s_input_transfer->num_bytes = input_packet_size;
	s_input_transfer->callback = input_transfer_cb;

	err = usb_host_transfer_submit(s_input_transfer);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "启动 XInput 输入传输失败: %s", esp_err_to_name(err));
		close_current_device(false);
		return;
	}

	ESP_LOGI(TAG, "XInput 手柄已连接：接口=%u IN端点=0x%02x 包长=%u",
			 s_interface_number, s_input_endpoint, input_packet_size);
}

static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
	(void)arg;
	if (event_msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
		start_xinput_device(event_msg->new_dev.address);
	} else if (event_msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE &&
			   event_msg->dev_gone.dev_hdl == s_device) {
		ESP_LOGI(TAG, "XInput 手柄已断开");
		s_device_gone = true;
		if (s_input_transfer == NULL) {
			close_current_device(true);
		}
	}
}

static void usb_host_daemon_task(void *arg)
{
	(void)arg;
	while (true) {
		uint32_t event_flags = 0;
		esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
		if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
			ESP_LOGE(TAG, "USB Host 事件处理失败: %s", esp_err_to_name(err));
		}
	}
}

static void xinput_client_task(void *arg)
{
	(void)arg;
	const usb_host_client_config_t client_config = {
		.is_synchronous = false,
		.max_num_event_msg = USB_CLIENT_EVENT_QUEUE_SIZE,
		.async = {
			.client_event_callback = client_event_cb,
			.callback_arg = NULL,
		},
	};
	ESP_ERROR_CHECK(usb_host_client_register(&client_config, &s_client));

	while (true) {
		esp_err_t err = usb_host_client_handle_events(s_client, pdMS_TO_TICKS(100));
		if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
			ESP_LOGE(TAG, "USB 客户端事件处理失败: %s", esp_err_to_name(err));
		}
	}
}

void app_main(void)
{
	esp_err_t err = start_wifi_access_point();
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "启动 Wi-Fi AP 失败: %s", esp_err_to_name(err));
		return;
	}
	BaseType_t result = xTaskCreate(input_redirection_task, "input_redirection", 4096,
									NULL, 5, NULL);
	if (result != pdPASS) {
		ESP_LOGE(TAG, "无法创建 Input Redirection UDP 任务");
		return;
	}
	result = xTaskCreate(dns_server_task, "local_dns", 4096, NULL, 4, NULL);
	if (result != pdPASS) {
		ESP_LOGE(TAG, "无法创建本地 DNS 任务");
		return;
	}
	result = xTaskCreate(http_connection_test_task, "conntest_http", 4096,
							NULL, 4, NULL);
	if (result != pdPASS) {
		ESP_LOGE(TAG, "无法创建连接测试 HTTP 任务");
		return;
	}
	result = xTaskCreate(udp_probe_sink_task, "udp_probe_10025", 3072,
							(void *)(uintptr_t)10025, 4, NULL);
	if (result != pdPASS) {
		ESP_LOGE(TAG, "无法创建 UDP 10025 探测任务");
		return;
	}
	result = xTaskCreate(udp_probe_sink_task, "udp_probe_33334", 3072,
							(void *)(uintptr_t)33334, 4, NULL);
	if (result != pdPASS) {
		ESP_LOGE(TAG, "无法创建 UDP 33334 探测任务");
		return;
	}

	const usb_host_config_t host_config = {
		.skip_phy_setup = false,
		.intr_flags = 0,
	};
	err = usb_host_install(&host_config);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "安装 USB Host 失败: %s", esp_err_to_name(err));
		return;
	}
	ESP_LOGI(TAG, "USB Host 已启动，等待 XInput 手柄");

	result = xTaskCreate(usb_host_daemon_task, "usb_host", 4096, NULL, 5, NULL);
	if (result != pdPASS) {
		ESP_LOGE(TAG, "无法创建 USB Host 任务");
		return;
	}
	result = xTaskCreate(xinput_client_task, "xinput_client", 6144, NULL, 5, NULL);
	if (result != pdPASS) {
		ESP_LOGE(TAG, "无法创建 XInput 客户端任务");
	}
}
