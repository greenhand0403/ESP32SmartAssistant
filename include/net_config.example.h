#pragma once
#define NET_WIFI_SSID "YOUR_SSID"
#define NET_WIFI_PASSWORD "YOUR_PASSWORD"
#define NET_MP3_URL "http://192.168.1.100:8000/test.mp3"
static const char NET_ROOT_CA[] = R"PEM(
-----BEGIN CERTIFICATE-----
这里替换成下载的完整根证书内容
-----END CERTIFICATE-----
)PEM";