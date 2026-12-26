#include "asr_client.h"
#include "asr_config.h"
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <base64.h>
#include <mbedtls/md.h>
#include <time.h>

using namespace websockets;
static const char *HOST = "ws-api.xfyun.cn";
static const char *PATH = "/v2/iat";

static String url_encode(const String &s)
{
    String out;
    const char *hex = "0123456789ABCDEF";
    for (size_t i = 0; i < s.length(); ++i)
    {
        uint8_t c = (uint8_t)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out += (char)c;
        else
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

static String make_url()
{
    time_t now = time(nullptr);
    if (now < 1700000000)
        return "";
    struct tm utc = {};
    if (!gmtime_r(&now, &utc))
        return "";
    char date[40];
    if (!strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &utc))
        return "";
    String origin = String("host: ") + HOST + "\ndate: " + date +
                    "\nGET " + PATH + " HTTP/1.1";
    unsigned char digest[32];
    auto *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md || mbedtls_md_hmac(md,
                               (const unsigned char *)ASR_API_SECRET, strlen(ASR_API_SECRET),
                               (const unsigned char *)origin.c_str(), origin.length(), digest) != 0)
        return "";
    String sign = base64::encode(digest, sizeof(digest));
    String auth = String("api_key=\"") + ASR_API_KEY +
                  "\", algorithm=\"hmac-sha256\", headers=\"host date request-line\", signature=\"" +
                  sign + "\"";
    String encoded = base64::encode((const uint8_t *)auth.c_str(), auth.length());
    return String("wss://") + HOST + PATH + "?authorization=" + url_encode(encoded) +
           "&date=" + url_encode(String(date)) + "&host=" + url_encode(String(HOST));
}

static bool send_audio(WebsocketsClient &ws, const uint8_t *p,
                       size_t bytes, int status)
{
    DynamicJsonDocument doc(4096);
    if (status == 0)
    {
        doc["common"]["app_id"] = ASR_APP_ID;
        doc["business"]["domain"] = "iat";
        doc["business"]["language"] = "zh_cn";
        doc["business"]["accent"] = "mandarin";
    }
    JsonObject data = doc.createNestedObject("data");
    data["status"] = status;
    if (status != 2)
    {
        data["format"] = "audio/L16;rate=16000";
        data["encoding"] = "raw";
        data["audio"] = base64::encode(p, bytes);
    }
    if (doc.overflowed())
        return false;
    String json;
    if (!serializeJson(doc, json))
        return false;
    return ws.send(json);
}

bool asr_recognize(const int16_t *pcm, size_t samples, String &text)
{
    text = "";
    if (!pcm || !samples)
        return false;
    String url = make_url();
    if (!url.length())
        return false;
    bool failed = false, done = false, eof_sent = false;
    WebsocketsClient ws;
    ws.setCACert(ASR_ROOT_CA);
    ws.onMessage([&](WebsocketsMessage msg)
                 {
        DynamicJsonDocument doc(8192); // heap，不放 NET 栈
        if (deserializeJson(doc, msg.data())) {
            Serial.println("[ASR] JSON parse failed");
            failed = true;
            return;
        }
        int code = doc["code"] | -1;
        if (code != 0) {
            Serial.printf("[ASR] code=%d\n", code);
            failed = true;
            return;
        }
        for (JsonObject item : doc["data"]["result"]["ws"].as<JsonArray>()) {
            const char *w = item["cw"][0]["w"] | "";
            if (text.length() + strlen(w) > 1024) {
                failed = true;
                return;
            }
            text += w;
        }
        if ((doc["data"]["status"] | -1) == 2) done = true; });
    uint32_t t = millis();
    Serial.printf("[ASR] WSS begin heap=%u\n", ESP.getFreeHeap());
    if (!ws.connect(url))
    {
        Serial.println("[ASR] WSS connect failed");
        ws.close();
        return false;
    }
    Serial.printf("[ASR] Connected ms=%u\n", (unsigned)(millis() - t));
    t = millis();
    auto *p = reinterpret_cast<const uint8_t *>(pcm);
    size_t total = samples * sizeof(int16_t), sent = 0;
    while (!failed && !done && sent < total)
    {
        ws.poll();
        if (failed || done || !ws.available() || millis() - t >= 30000)
            break;
        size_t n = min((size_t)1280, total - sent);
        uint32_t frame_start = millis();
        if (!send_audio(ws, p + sent, n, sent == 0 ? 0 : 1))
        {
            failed = true;
            break;
        }
        sent += n;
        // 发送间隔约 40ms，同时处理服务端消息，避免长时间不 poll
        while (!failed && !done && millis() - frame_start < 40)
        {
            ws.poll();
            if (!ws.available())
                break;
            vTaskDelay(1);
        }
    }
    if (!failed && !done && sent == total && ws.available())
        eof_sent = send_audio(ws, nullptr, 0, 2);
    if (eof_sent)
    {
        uint32_t wait = millis();
        while (!failed && !done && millis() - wait < 10000)
        {
            ws.poll();
            if (!ws.available() && !done)
                break;
            vTaskDelay(1);
        }
    }
    ws.close();
    bool ok = !failed && eof_sent && done && sent == total && text.length() > 0;
    Serial.printf("[ASR] sent=%u/%u eof=%d final=%d ok=%d\n",
                  (unsigned)sent, (unsigned)total, eof_sent, done, ok);
    return ok;
}