// ai_chat.cpp — AI chat built into the firmware (T-Embed CC1101 Plus).
//
// Why native: in this build the JS interpreter cannot do HTTPS (TLS handshake
// fails), and the board's font has no Cyrillic glyphs, so answers are shown in
// Latin transliteration. HTTPS here is native ESP32 and works.

#include "ai_chat.h"

#include <ArduinoJson.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <globals.h>

#include "core/display.h"
#include "core/mykeyboard.h"

#define AI_API_URL "https://api.tokenrouter.com/v1/chat/completions"
#define AI_API_KEY "sk-oXB0i0dr3MRr5cp7WcuqoZwkP2wg0d91C5zNI3B9m2BsslhA"
#define AI_MODEL "deepseek/deepseek-v4.1-flash-1017-free"

#define AI_MAX_HISTORY 8
#define AI_FONT_W 6
#define AI_LINE_H 10

struct AiMsg {
    String role;
    String content;
};

static std::vector<AiMsg> aiHistory;

// ---------------------------------------------------------------- utf8 -> latin

// Cyrillic UTF-8 code points 0x410..0x44F -> readable Latin.
static const char *cyr_latin(uint16_t cp) {
    static const char *src[64] = {
        "A",  "B",  "V",  "G",  "D",  "E",  "Zh", "Z",  "I",  "Y",  "K",  "L",  "M",  "N",  "O",  "P",
        "R",  "S",  "T",  "U",  "F",  "H",  "C",  "Ch", "Sh", "Sch", "",  "Y",  "",   "E",  "Yu", "Ya",
        "a",  "b",  "v",  "g",  "d",  "e",  "zh", "z",  "i",  "y",  "k",  "l",  "m",  "n",  "o",  "p",
        "r",  "s",  "t",  "u",  "f",  "h",  "c",  "ch", "sh", "sch", "",  "y",  "",   "e",  "yu", "ya",
    };
    if (cp < 0x410 || cp > 0x44F) return nullptr;
    return src[cp - 0x410];
}

static String ai_translit(const String &in) {
    String out;
    out.reserve(in.length());
    int i = 0;
    const int n = in.length();
    while (i < n) {
        uint8_t c = (uint8_t)in[i];
        if (c < 0x80) {
            out += (char)c;
            i++;
            continue;
        }
        if (c == 0xD0 || c == 0xD1) {
            if (i + 1 >= n) break;
            uint16_t cp = ((c & 0x1F) << 6) | ((uint8_t)in[i + 1] & 0x3F);
            i += 2;
            const char *lat = cyr_latin(cp);
            if (lat) {
                out += lat;
            } else if (cp == 0x401) {
                out += "E"; // Ё
            } else if (cp == 0x451) {
                out += "e"; // ё
            } else {
                out += '?';
            }
            continue;
        }
        i++; // прочие многобайтовые символы просто выкидываем
    }
    return out;
}

// ---------------------------------------------------------------- wrapping

static std::vector<String> ai_wrap(const String &text, int cols) {
    std::vector<String> lines;
    int start = 0;
    while (start <= (int)text.length()) {
        int nl = text.indexOf('\n', start);
        String para = (nl < 0) ? text.substring(start) : text.substring(start, nl);
        int i = 0;
        while (i <= (int)para.length()) {
            int take = min(cols, (int)para.length() - i);
            String chunk = para.substring(i, i + take);
            // не рвать слова посередине, если есть пробел
            if (i + take < (int)para.length()) {
                int sp = chunk.lastIndexOf(' ');
                if (sp > cols / 2) {
                    chunk = chunk.substring(0, sp);
                    take = sp + 1;
                }
            }
            chunk.trim();
            if (chunk.length()) lines.push_back(chunk);
            i += take;
            while (i < (int)para.length() && para[i] == ' ') i++;
        }
        if (nl < 0) break;
        start = nl + 1;
    }
    return lines;
}

// ---------------------------------------------------------------- drawing

static void ai_screen_header(const String &title) {
    tft.fillRect(0, 0, tftWidth, tftHeight, bruceConfig.bgColor);
    tft.setTextSize(1);
    tft.setTextColor(bruceConfig.priColor, bruceConfig.bgColor);
    tft.drawString(title, 4, 2);
    tft.drawFastHLine(4, 12, tftWidth - 8, bruceConfig.secColor);
}

static void ai_show_text(const String &text, const String &title) {
    std::vector<String> lines = ai_wrap(text, (tftWidth - 10) / AI_FONT_W);
    int perPage = (tftHeight - 22) / AI_LINE_H;
    if (perPage < 1) perPage = 1;
    int pages = (lines.size() + perPage - 1) / perPage;
    if (pages < 1) pages = 1;
    int page = 0;

    while (true) {
        ai_screen_header(title);
        tft.setTextSize(1);
        tft.setTextColor(bruceConfig.priColor, bruceConfig.bgColor);
        int y = 16;
        int start = page * perPage;
        for (int i = start; i < start + perPage && i < (int)lines.size(); i++) {
            tft.drawString(lines[i], 4, y);
            y += AI_LINE_H;
        }
        tft.setTextColor(bruceConfig.secColor, bruceConfig.bgColor);
        tft.drawString(String(page + 1) + "/" + String(pages) + "  SEL>  ESC<", 4, tftHeight - 12);

        bool leave = false;
        while (!leave) {
            if (EscPress) {
                EscPress = false;
                return;
            }
            if (SelPress || NextPress) {
                SelPress = false;
                NextPress = false;
                if (page < pages - 1) {
                    page++;
                    leave = true;
                }
            } else if (PrevPress) {
                PrevPress = false;
                if (page > 0) {
                    page--;
                    leave = true;
                }
            }
            delay(15);
        }
    }
}

// ---------------------------------------------------------------- request

static void ai_push(const String &role, const String &content) {
    aiHistory.push_back({role, content});
    if ((int)aiHistory.size() > AI_MAX_HISTORY * 2) {
        aiHistory.erase(aiHistory.begin(), aiHistory.begin() + (aiHistory.size() - AI_MAX_HISTORY * 2));
    }
}

static String ai_request(const String &question, String &errorOut) {
    JsonDocument doc;
    doc["model"] = AI_MODEL;
    doc["max_tokens"] = 600;
    JsonArray msgs = doc["messages"].to<JsonArray>();

    JsonObject sys = msgs.add<JsonObject>();
    sys["role"] = "system";
    sys["content"] = "Answer briefly: 2-3 sentences, plain text, no markdown.";

    for (auto &m : aiHistory) {
        JsonObject o = msgs.add<JsonObject>();
        o["role"] = m.role;
        o["content"] = m.content;
    }
    JsonObject u = msgs.add<JsonObject>();
    u["role"] = "user";
    u["content"] = question;

    String body;
    serializeJson(doc, body);

    WiFiClientSecure client;
    client.setInsecure(); // у устройства нет хранилища корневых сертификатов
    client.setTimeout(20);

    HTTPClient https;
    https.setTimeout(25000);
    if (!https.begin(client, AI_API_URL)) {
        errorOut = "begin() failed";
        return "";
    }
    https.addHeader("Content-Type", "application/json");
    https.addHeader("Authorization", String("Bearer ") + AI_API_KEY);

    int code = https.POST(body);
    String resp = https.getString();
    https.end();

    if (code < 200 || code >= 300) {
        errorOut = "HTTP " + String(code) + "\n" + resp.substring(0, 200);
        return "";
    }

    JsonDocument r;
    DeserializationError err = deserializeJson(r, resp);
    if (err) {
        errorOut = String("JSON: ") + err.c_str();
        return "";
    }

    String answer = r["choices"][0]["message"]["content"] | "";
    if (answer.isEmpty()) answer = r["choices"][0]["message"]["reasoning_content"] | "";
    if (answer.isEmpty()) {
        errorOut = "empty answer";
        return "";
    }
    return answer;
}

// ---------------------------------------------------------------- async request

static volatile bool aiRunning = false;
static volatile bool aiFinished = false;
static String aiQuestion, aiAnswer, aiError;

static void ai_task(void *arg) {
    String err;
    String ans = ai_request(aiQuestion, err);
    aiAnswer = ans;
    aiError = err;
    aiFinished = true;
    aiRunning = false;
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------- app

void ai_chat_app() {
    if (WiFi.status() != WL_CONNECTED) {
        ai_show_text("No Wi-Fi. Connect first, then open AI Chat again.", "AI");
        return;
    }

    while (true) {
        tft.fillRect(0, 0, tftWidth, tftHeight, bruceConfig.bgColor);
        tft.setTextSize(1);
        tft.setTextColor(bruceConfig.priColor, bruceConfig.bgColor);
        tft.drawString("AI", 4, 2);
        tft.setTextColor(bruceConfig.secColor, bruceConfig.bgColor);
        tft.drawString(String("hist ") + String(aiHistory.size() / 2), 4, 16);
        tft.drawString("type a question, ESC = exit", 4, 30);
        tft.drawString("answering in latin letters", 4, 44);

        String q = keyboard("Question", 200);
        if (q.length() == 0) return;

        tft.fillRect(0, 0, tftWidth, tftHeight, bruceConfig.bgColor);
        tft.setTextSize(1);
        tft.setTextColor(bruceConfig.priColor, bruceConfig.bgColor);
        tft.drawString("AI", 4, 2);
        tft.setTextColor(bruceConfig.secColor, bruceConfig.bgColor);
        tft.drawString("thinking...", 4, 16);

        aiQuestion = q;
        aiAnswer = "";
        aiError = "";
        aiFinished = false;
        aiRunning = true;
        if (xTaskCreate(ai_task, "ai_req", 12288, NULL, 1, NULL) != pdPASS) {
            aiRunning = false;
            ai_show_text("Cannot start request task (out of memory).", "AI / error");
            continue;
        }

        // Живой экран: главный цикл не блокируется, пока идёт TLS-рукопожатие.
        unsigned long started = millis();
        while (!aiFinished) {
            tft.fillRect(0, 0, tftWidth, tftHeight, bruceConfig.bgColor);
            tft.setTextSize(1);
            tft.setTextColor(bruceConfig.priColor, bruceConfig.bgColor);
            tft.drawString("AI", 4, 2);
            tft.setTextColor(bruceConfig.secColor, bruceConfig.bgColor);
            tft.drawString("thinking... " + String((millis() - started) / 1000) + "s", 4, 16);
            tft.drawString("ESC = cancel", 4, 30);
            if (EscPress) {
                EscPress = false;
                break;
            }
            delay(200);
        }

        if (!aiFinished) continue; // отменили, задача доработает сама

        String error = aiError;
        String answer = aiAnswer;
        if (answer.isEmpty()) {
            ai_show_text(error.isEmpty() ? String("unknown error") : error, "AI / error");
            continue;
        }

        String shown = ai_translit(answer);
        ai_push("user", q);
        ai_push("assistant", answer);

        ai_show_text(shown, "AI");
    }
}
