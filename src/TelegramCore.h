#ifndef TELEGRAM_CORE_H
#define TELEGRAM_CORE_H

#include <Arduino.h>
#define ARDUINOJSON_USE_LONG_LONG 1
#include <ArduinoJson.h>
#include <vector>
#include <stdlib.h>
#include <errno.h>

struct TResult {
    int64_t chatId;
    int64_t messageId;
    int64_t threadId; // ID топика/темы в супергруппе (если есть, иначе 0)
    String text;
    String from;
};

class TelegramCore {
public:
    // Поиск команды в начале текста с учетом '/' или без (с проверкой границы слова)
    static bool is_command(const String& in, const String& command) {
        size_t cmdLen = command.length();
        if (cmdLen == 0) return false;

        const char* s = in.c_str();
        size_t inLen = in.length();

        if (s[0] == '/' && command[0] != '/') {
            ++s;
            --inLen;
        }

        if (inLen < cmdLen) return false;
        if (memcmp(s, command.c_str(), cmdLen) != 0) return false;

        char next = s[cmdLen];
        return (next == '\0' || next == ' ' || next == '@' || next == '\t' || next == '\r' || next == '\n');
    }

    // Безопасный парсинг одного 64-битного ID из диапазона [start, end)
    static bool parseChatId(const char* start, const char* end, int64_t& outId) {
        while (start < end && (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')) {
            ++start;
        }
        while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
            --end;
        }
        if (start >= end) return false;

        const char* p = start;
        if (*p == '-' || *p == '+') ++p;
        if (p >= end) return false;
        while (p < end) {
            if (*p < '0' || *p > '9') return false;
            ++p;
        }

        char buf[24];
        size_t len = (size_t)(end - start);
        if (len >= sizeof(buf)) return false;
        memcpy(buf, start, len);
        buf[len] = '\0';

        char* endPtr = nullptr;
        errno = 0;
        long long val = strtoll(buf, &endPtr, 10);
        if (errno == ERANGE || endPtr != buf + len || val == 0) {
            return false;
        }
        outId = (int64_t)val;
        return true;
    }

    // Проверка, есть ли чат в белом списке (точное совпадение 64-битного ID)
    static bool isWhitelisted(const int64_t& chatId, const String& whiteList) {
        if (chatId == 0 || whiteList.length() == 0) return false;
        const char* p = whiteList.c_str();
        while (*p) {
            const char* comma = strchr(p, ',');
            const char* end = comma ? comma : (p + strlen(p));
            int64_t id = 0;
            if (parseChatId(p, end, id) && id == chatId) {
                return true;
            }
            if (!comma) break;
            p = comma + 1;
        }
        return false;
    }

    // Извлечение первого валидного 64-битного ID из списка
    static int64_t extractFirstNumber(const String& whiteList) {
        const char* p = whiteList.c_str();
        while (*p) {
            const char* comma = strchr(p, ',');
            const char* end = comma ? comma : (p + strlen(p));
            int64_t id = 0;
            if (parseChatId(p, end, id)) {
                return id;
            }
            if (!comma) break;
            p = comma + 1;
        }
        return 0;
    }

    // Формирование JSON для getUpdates
    static String buildGetUpdatesPayload(int64_t offset, uint8_t limit = 5, uint8_t timeout = 0) {
        JsonDocument doc;
        doc[F("offset")] = offset;
        doc[F("limit")] = limit;
        if (timeout > 0) {
            doc[F("timeout")] = timeout;
        }
        String payload;
        serializeJson(doc, payload);
        return payload;
    }

    // Формирование JSON для sendMessage (с поддержкой меню [MENU], HTML-тегов и топиков)
    static String buildSendMessagePayload(int64_t chatId, const char* message, int64_t threadId = 0) {
        if (!message) message = "";

        JsonDocument doc;
        doc[F("chat_id")] = chatId;

        if (threadId > 0) {
            doc[F("message_thread_id")] = threadId;
        }

        const char* token = strstr_P(message, PSTR("[MENU]"));
        const char* textEnd = token ? token : (message + strlen(message));

        // Автоопределение HTML-разметки: ищем закрывающий тег "</" только в тексте (до [MENU])
        const char* htmlClose = strstr_P(message, PSTR("</"));
        if (htmlClose && htmlClose < textEnd) {
            doc[F("parse_mode")] = F("HTML");
        }

        if (token) {
            doc[F("text")] = JsonString(message, (size_t)(token - message));

            JsonObject reply_markup = doc[F("reply_markup")].to<JsonObject>();
            const char* p = token + 6; // пропустить [MENU]

            JsonArray keyboard;
            JsonArray currentRow;
            bool hasButtons = false;

            while (*p) {
                const char* sep = strpbrk(p, "\n\t");
                const char* end = sep ? sep : (p + strlen(p));

                const char* btnStart = p;
                const char* btnEnd = end;
                while (btnStart < btnEnd && *btnStart == '\r') ++btnStart;
                while (btnEnd > btnStart && btnEnd[-1] == '\r') --btnEnd;

                if (btnEnd > btnStart) {
                    if (!hasButtons) {
                        reply_markup[F("resize_keyboard")] = true;
                        reply_markup[F("persistent")] = true;
                        keyboard = reply_markup[F("keyboard")].to<JsonArray>();
                        hasButtons = true;
                    }
                    if (!currentRow) {
                        currentRow = keyboard.add<JsonArray>();
                    }
                    JsonObject btn = currentRow.add<JsonObject>();
                    btn[F("text")] = JsonString(btnStart, (size_t)(btnEnd - btnStart));
                }

                if (!sep) break;
                if (*sep == '\n') {
                    currentRow = JsonArray();
                }
                p = sep + 1;
            }

            if (!hasButtons) {
                reply_markup[F("remove_keyboard")] = true;
            }
        } else {
            doc[F("text")] = message;
        }

        String payload;
        serializeJson(doc, payload);
        return payload;
    }

    // Формирование JSON для editMessageText
    static String buildEditMessagePayload(int64_t chatId, int64_t messageId, const char* message) {
        if (!message) message = "";

        JsonDocument doc;
        doc[F("chat_id")] = chatId;
        doc[F("message_id")] = messageId;
        doc[F("text")] = message;

        // Автоопределение HTML-разметки
        if (strstr_P(message, PSTR("</"))) {
            doc[F("parse_mode")] = F("HTML");
        }

        String payload;
        serializeJson(doc, payload);
        return payload;
    }

    // Формирование JSON для deleteMessage
    static String buildDeleteMessagePayload(int64_t chatId, int64_t messageId) {
        JsonDocument doc;
        doc[F("chat_id")] = chatId;
        doc[F("message_id")] = messageId;
        String payload;
        serializeJson(doc, payload);
        return payload;
    }

    // Формирование JSON для deleteMessages
    static String buildDeleteMessagesPayload(int64_t chatId, const std::vector<int64_t>& messageIds) {
        JsonDocument doc;
        doc[F("chat_id")] = chatId;
        JsonArray array = doc[F("message_ids")].to<JsonArray>();
        for (auto id : messageIds) {
            array.add(id);
        }
        String payload;
        serializeJson(doc, payload);
        return payload;
    }
};

#endif
