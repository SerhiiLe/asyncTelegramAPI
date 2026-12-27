#ifndef ASYNC_TELEGRAM_API_H
#define ASYNC_TELEGRAM_API_H

#include <Arduino.h>
#include <functional>
#include <queue>
#include <vector>
#include "TelegramCore.h"

#if defined(ESP8266)
    #include <ESP8266WiFi.h>
    #include <WiFiClientSecure.h>
    #include <WiFiClientSecureBearSSL.h>
    using TelegramClient = BearSSL::WiFiClientSecure;
#elif defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
    #include <WiFi.h>
    #include <WiFiClientSecure.h>
    #include <freertos/FreeRTOS.h>
    #include <freertos/task.h>
    #include <freertos/semphr.h>
    using TelegramClient = WiFiClientSecure;
#else
    #error "Platform not supported! Only ESP8266 and ESP32 are supported."
#endif

#ifndef QUEUE_SIZE
#define QUEUE_SIZE 32
#endif

#ifdef LOG_TELEGRAM_API
#undef LOG_TELEGRAM_API
#endif

#if defined(DEBUG) || defined(TG_DEBUG)
    #define LOG_TELEGRAM_API(func, ...) Serial.func(__VA_ARGS__)
#else
    #define LOG_TELEGRAM_API(func, ...) ;
#endif

// Коды ошибок для getLastError() и возврата checkMessage()
enum TgError {
    TG_OK = 0,                 // Ошибок нет / последняя операция успешна
    TG_ERR_CONNECTION = -1,    // Сбой подключения к api.telegram.org (DNS, TCP, TLS)
    TG_ERR_NO_WIFI = -2,       // Нет подключения к Wi-Fi
    TG_ERR_NO_TOKEN = -3,      // Токен бота не задан или короче 30 символов
    TG_ERR_TIMEOUT = -4,       // Таймаут ожидания ответа от сервера (Wait Timeout)
    TG_ERR_READ_TIMEOUT = -5,  // Таймаут / обрыв связи при получении данных ответа
    TG_ERR_HTTP = -6,          // Ошибка HTTP (код ответа не 200, например 400, 500, 502)
    TG_ERR_RATE_LIMIT = -7,    // Превышен лимит запросов (HTTP 429 Too Many Requests)
    TG_ERR_PARSE = -8,         // Ошибка парсинга JSON ответа
    TG_ERR_API = -9,           // Ошибка Telegram API (doc["ok"] == false)
    TG_ERR_QUEUE_FULL = -10    // Исходящая очередь сообщений переполнена
};

class AsyncTelegramAPI {
public:
    using CallbackType = std::function<String(TResult&)>;
    using OnSentCallback = std::function<void(int64_t messageId)>;

    // Строгий режим: если true, бот принимает сообщения только от _chatId или из белого списка whiteList.
    // Если false (по умолчанию) — бот отвечает на любой входящий запрос от любого пользователя.
    bool strict = false;

    // Белый список разрешенных ID чатов через запятую (например: "111617414, -100123456789")
    String whiteList;

    // Конструктор бота. На ESP32 параметр useTask=true запускает автомат в отдельной фоновой задаче FreeRTOS
    AsyncTelegramAPI(bool useTask = false) : _client() {
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        _useTask = useTask;
        _txMutex = xSemaphoreCreateMutex();
        _cfgMutex = xSemaphoreCreateMutex();
        _client.setHandshakeTimeout(5);
#else
        (void)useTask;
#endif
        _client.setInsecure();
#if defined(ESP8266)
        _client.setBufferSizes(1024, 512);
#endif
    }

    // Запрет копирования объекта (владеет сокетом, мьютексами и задачей FreeRTOS)
    AsyncTelegramAPI(const AsyncTelegramAPI&) = delete;
    AsyncTelegramAPI& operator=(const AsyncTelegramAPI&) = delete;

    // Деструктор бота. Завершает работу, останавливает задачу FreeRTOS и закрывает соединения
    ~AsyncTelegramAPI() {
        stop();
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_txMutex != nullptr) {
            vSemaphoreDelete(_txMutex);
            _txMutex = nullptr;
        }
        if (_cfgMutex != nullptr) {
            vSemaphoreDelete(_cfgMutex);
            _cfgMutex = nullptr;
        }
#endif
    }

    // --- Управление работой бота (start / stop) ---
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
    // Запуск работы бота с сетью (и фоновой задачи FreeRTOS, если включен useTask)
    bool start(BaseType_t core = 1, uint32_t stackSize = 8192, UBaseType_t priority = 1) {
#else
    // Запуск работы бота с сетью на ESP8266
    bool start(int core = 1, uint32_t stackSize = 8192, int priority = 1) {
        (void)core; (void)stackSize; (void)priority;
#endif
        if (_started) {
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
            if (!_useTask || _taskHandle != nullptr) return true;
#else
            return true;
#endif
        }

        _state = TG_IDLE;
        _currentReqType = REQ_NONE;
        _lastPollEndTime = 0;
        _lastConnectFailTime = 0;
        _hasConnectFail = false;
        _reconnectBackoffUntil = 0;
        _lastError = TG_OK;
        _tickStatus = 0;
        _lockCfg();
        bool hasPolling = (_longPollTimeout > 0 || _pollInterval > 0);
        _activeUntil = 0;
        _unlockCfg();
        _forcePoll = hasPolling;
        _pauseUntil = 0;
        _abortRequested = false;
        _started = true;

#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_useTask) {
            _running = true;
            BaseType_t res = xTaskCreatePinnedToCore(
                _taskWorker,
                "TgTask",
                stackSize,
                this,
                priority,
                const_cast<TaskHandle_t*>(&_taskHandle),
                core
            );

            if (res != pdPASS) {
                _running = false;
                _taskHandle = nullptr;
                _started = false;
                return false;
            }
        }
#endif
        return true;
    }

    // Полная остановка работы бота (сеть, сокет, задача FreeRTOS)
    bool stop() {
        _started = false;
        _abortRequested = true;

#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_taskHandle != nullptr) {
            _running = false;
            if (xTaskGetCurrentTaskHandle() != _taskHandle) {
                uint32_t startWait = millis();
                while (_taskHandle != nullptr && (uint32_t)(millis() - startWait) < 10000UL) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
                if (_taskHandle != nullptr) {
                    LOG_TELEGRAM_API(println, F("[TG] Warning: background task did not exit within timeout."));
                    _clearQueue();
                    return false;
                }
            } else {
                // Вызвано изнутри самой задачи FreeRTOS (например, из callback):
                // сокет закроется при выходе из цикла _taskWorker
                _clearQueue();
                return true;
            }
        }
#endif

        if (_client.connected()) {
            _client.stop();
        }
        _state = TG_IDLE;
        _currentReqType = REQ_NONE;
        _clearQueue();
        return true;
    }

    // Проверка, активна ли сейчас фоновая задача FreeRTOS
    bool isTaskRunning() const {
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        return (_taskHandle != nullptr);
#else
        return false;
#endif
    }

    // Включен ли режим фоновой задачи в объекте
    bool isTaskMode() const {
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        return _useTask;
#else
        return false;
#endif
    }

    // Запущен ли бот для работы с сетью
    bool isStarted() const {
        return _started;
    }

    // Установка токена бота (тип String)
    void setBotToken(const String& token) {
        _lockCfg();
        _botToken = token;
        _unlockCfg();
    }

    // Установка токена бота (тип const char*)
    void setBotToken(const char* token) {
        _lockCfg();
        _botToken = token ? token : "";
        _unlockCfg();
    }

    // Настройка чата по умолчанию
    void setChatID(int64_t chatId) {
        _lockCfg();
        _chatId = chatId;
        _unlockCfg();
    }

    // Получение ID чата по умолчанию (потокобезопасно)
    int64_t getChatID() const {
        _lockCfg();
        int64_t id = _chatId;
        _unlockCfg();
        return id;
    }

    // Настройка топика / темы по умолчанию для супергрупп
    void setThreadID(int64_t threadId) {
        _lockCfg();
        _threadId = threadId;
        _unlockCfg();
    }

    // Получение ID топика / темы по умолчанию (потокобезопасно)
    int64_t getThreadID() const {
        _lockCfg();
        int64_t id = _threadId;
        _unlockCfg();
        return id;
    }

    // Потокобезопасная установка белого списка чатов (рекомендуется в режиме useTask = true)
    void setWhiteList(const String& list) {
        _lockCfg();
        whiteList = list;
        _unlockCfg();
    }

    // Потокобезопасная установка белого списка чатов (const char*)
    void setWhiteList(const char* list) {
        _lockCfg();
        whiteList = list ? list : "";
        _unlockCfg();
    }

    // Потокобезопасное получение белого списка чатов
    String getWhiteList() const {
        _lockCfg();
        String copy = whiteList;
        _unlockCfg();
        return copy;
    }

    // Потокобезопасная установка строгого режима доступа
    void setStrict(bool enabled) {
        _lockCfg();
        strict = enabled;
        _unlockCfg();
    }

    // Потокобезопасная проверка строгого режима доступа
    bool isStrict() const {
        _lockCfg();
        bool s = strict;
        _unlockCfg();
        return s;
    }

    // Установка коллбека для входящих сообщений
    void attachCallback(CallbackType cb) {
        _lockCfg();
        _callback = std::move(cb);
        _unlockCfg();
    }

    // Настройка Long Polling (от 10 до 50 секунд, 0 - выключено / short polling)
    void setLongPoll(uint8_t timeoutSeconds) {
        _lockCfg();
        if (timeoutSeconds == 0) {
            _longPollTimeout = 0;
        } else {
            _longPollTimeout = constrain(timeoutSeconds, 10, 50);
        }
        // Явный setLongPoll (включая 0) отменяет интерактивный режим
        _interactiveWindow = 0;
        _activeUntil = 0;
        _wasInteractive = false;
        _unlockCfg();
    }

    // Настройка периода опроса для short polling (в секундах)
    void setInterval(uint32_t intervalSeconds) {
        _lockCfg();
        _pollInterval = intervalSeconds * 1000UL;
        _longPollTimeout = 0; // явный setInterval отключает LongPoll
        _interactiveWindow = 0; // и интерактивное окно
        _activeUntil = 0;
        _wasInteractive = false;
        _unlockCfg();
    }

    // Настройка интерактивного окна: при получении команды бот переходит в Long Polling
    // на windowSeconds секунд с момента последнего сообщения
    void setInteractiveWindow(uint32_t windowSeconds, uint8_t fastLongPollTimeout = 20, uint16_t slowShortPollTimeout = 120) {
        _lockCfg();
        _interactiveWindow = windowSeconds;
        _interactiveLongPoll = constrain(fastLongPollTimeout, 10, 50);
        _longPollTimeout = 0;  // В покое используем Short Polling (timeout=0)
        _activeUntil = 0;      // До первого события находимся в покое
        _wasInteractive = false;
        _pollInterval = slowShortPollTimeout * 1000UL;
        _unlockCfg();
    }

     // Принудительная активация интерактивного окна прямо сейчас (без ожидания входящих/исходящих)
    void triggerInteractive() {
        _lockCfg();
        if (_interactiveWindow > 0) {
            uint32_t until = millis() + (_interactiveWindow * 1000UL);
            if (until == 0) until = 1;
            _activeUntil = until;
        }
        _unlockCfg();
    }

    // Активно ли сейчас интерактивное окно
    bool isInteractive() const {
        _lockCfg();
        bool active = _isInteractiveUnlocked();
        _unlockCfg();
        return active;
    }

    // Сколько секунд интерактивного окна осталось
    uint32_t getInteractiveRemaining() const {
        _lockCfg();
        uint32_t rem = _isInteractiveUnlocked() ? ((_activeUntil - millis()) / 1000UL) : 0;
        _unlockCfg();
        return rem;
    }

    // Разовая пауза всех сетевых запросов (в секундах). 0 - отмена паузы.
    void setNext(uint32_t seconds = 0) {
        if (seconds == 0) {
            _pauseUntil = 0;
            _abortRequested = false;
            LOG_TELEGRAM_API(println, F("[TG] Pause cancelled. Resuming normal operations."));
        } else {
            uint32_t until = millis() + (seconds * 1000UL);
            if (until == 0) until = 1; // Защита от попадания в 0 при переполнении millis()
            _pauseUntil = until;
            _abortRequested = true;
            LOG_TELEGRAM_API(printf_P, PSTR("[TG] Pausing ALL requests for %lu seconds.\n"), (long unsigned int)seconds);
        }
    }

    // Находится ли бот сейчас на паузе по setNext
    bool isPaused() const {
        return (_pauseUntil != 0 && (int32_t)(millis() - _pauseUntil) < 0);
    }

    // Сколько секунд паузы осталось
    uint32_t getNextRemaining() const {
        if (!isPaused()) return 0;
        return (_pauseUntil - millis()) / 1000UL;
    }

    // Готов ли бот принимать и отправлять команды
    bool isReady() const {
        return (_started && WiFi.status() == WL_CONNECTED && _state == TG_IDLE && !isPaused());
    }

    // Код последней ошибки
    int getLastError() const {
        return _lastError;
    }

    // Текстовая расшифровка кода последней ошибки
    const __FlashStringHelper* getLastErrorText() const {
        return getErrorText(_lastError);
    }

    // Статическая функция расшифровки любого кода ошибки
    static const __FlashStringHelper* getErrorText(int code) {
        switch (code) {
            case TG_OK: return F("OK");
            case TG_ERR_CONNECTION: return F("Connection failed");
            case TG_ERR_NO_WIFI: return F("WiFi not connected");
            case TG_ERR_NO_TOKEN: return F("Invalid bot token");
            case TG_ERR_TIMEOUT: return F("Response timeout");
            case TG_ERR_READ_TIMEOUT: return F("Data read timeout");
            case TG_ERR_HTTP: return F("HTTP error");
            case TG_ERR_RATE_LIMIT: return F("Rate limit (429)");
            case TG_ERR_PARSE: return F("JSON parse error");
            case TG_ERR_API: return F("Telegram API error");
            case TG_ERR_QUEUE_FULL: return F("Tx queue full");
            default: return F("Unknown error");
        }
    }

    // Количество сообщений в очереди на отправку
    size_t getQueueSize() const {
        _lockTx();
        size_t sz = _txQueue.size();
        _unlockTx();
        return sz;
    }

    // --- Методы отправки сообщений ---
    // Автоопределение HTML: если в тексте найден закрывающий тег "</", парсер автоматически включает parse_mode = "HTML"
    // Опциональный параметр onSent (callback) вызывается в момент фактической доставки с ID созданного сообщения (или 0 при ошибке)

    // Отправка сообщения в указанный чат (String) с опциональным указанием топика (threadId) и callback доставки (onSent)
    bool sendMessage(int64_t chatId, const String& text, int64_t threadId = 0, OnSentCallback onSent = nullptr) {
        return _enqueueTx(TxItem::SEND, chatId, 0, {}, text, threadId, onSent);
    }

    // Отправка сообщения в указанный чат (const char*) с опциональным указанием топика (threadId) и callback доставки (onSent)
    bool sendMessage(int64_t chatId, const char* text, int64_t threadId = 0, OnSentCallback onSent = nullptr) {
        return sendMessage(chatId, String(text), threadId, onSent);
    }

    // Отправка сообщения в указанный чат (String) с callback доставки (onSent)
    bool sendMessage(int64_t chatId, const String& text, OnSentCallback onSent) {
        return sendMessage(chatId, text, 0, onSent);
    }

    // Отправка сообщения в указанный чат (const char*) с callback доставки (onSent)
    bool sendMessage(int64_t chatId, const char* text, OnSentCallback onSent) {
        return sendMessage(chatId, String(text), 0, onSent);
    }

    // Отправка сообщения в чат по умолчанию (String) с опциональным указанием топика (threadId) и callback доставки (onSent)
    bool sendMessage(const String& text, int64_t threadId = 0, OnSentCallback onSent = nullptr) {
        int64_t cid = getChatID();
        return cid ? sendMessage(cid, text, threadId, onSent) : false;
    }

    // Отправка сообщения в чат по умолчанию (const char*) с опциональным указанием топика (threadId) и callback доставки (onSent)
    bool sendMessage(const char* text, int64_t threadId = 0, OnSentCallback onSent = nullptr) {
        int64_t cid = getChatID();
        return cid ? sendMessage(cid, String(text), threadId, onSent) : false;
    }

    // Отправка сообщения в чат по умолчанию (String) с callback доставки (onSent)
    bool sendMessage(const String& text, OnSentCallback onSent) {
        int64_t cid = getChatID();
        return cid ? sendMessage(cid, text, 0, onSent) : false;
    }

    // Отправка сообщения в чат по умолчанию (const char*) с callback доставки (onSent)
    bool sendMessage(const char* text, OnSentCallback onSent) {
        int64_t cid = getChatID();
        return cid ? sendMessage(cid, String(text), 0, onSent) : false;
    }

    // Массовая рассылка сообщения по указанному белому списку ID чатов (через запятую) с опциональным указанием топика
    bool sendMessageToAll(const String& targetWhiteList, const String& text, int64_t threadId = 0) {
        bool anyQueued = false;
        const char* p = targetWhiteList.c_str();
        while (*p) {
            const char* comma = strchr(p, ',');
            const char* end = comma ? comma : (p + strlen(p));
            int64_t id = 0;
            if (TelegramCore::parseChatId(p, end, id)) {
                if (sendMessage(id, text, threadId)) {
                    anyQueued = true;
                }
            }
            if (!comma) break;
            p = comma + 1;
        }
        return anyQueued;
    }

    // Массовая рассылка сообщения по белому списку объекта (whiteList) с опциональным указанием топика
    bool sendMessageToAll(const String& text, int64_t threadId = 0) {
        String wl = getWhiteList();
        return wl.length() > 0 ? sendMessageToAll(wl, text, threadId) : false;
    }

    // Редактирование сообщения в указанном чате по messageId (String) с опциональным callback доставки
    bool editMessage(int64_t chatId, int64_t messageId, const String& text, OnSentCallback onSent = nullptr) {
        return _enqueueTx(TxItem::EDIT, chatId, messageId, {}, text, 0, onSent);
    }

    // Редактирование сообщения в указанном чате по messageId (const char*) с опциональным callback доставки
    bool editMessage(int64_t chatId, int64_t messageId, const char* text, OnSentCallback onSent = nullptr) {
        return editMessage(chatId, messageId, String(text), onSent);
    }

    // Редактирование сообщения в чате по умолчанию по messageId (String) с опциональным callback доставки
    bool editMessage(int64_t messageId, const String& text, OnSentCallback onSent = nullptr) {
        int64_t cid = getChatID();
        return cid ? editMessage(cid, messageId, text, onSent) : false;
    }

    // Редактирование сообщения в чате по умолчанию по messageId (const char*) с опциональным callback доставки
    bool editMessage(int64_t messageId, const char* text, OnSentCallback onSent = nullptr) {
        int64_t cid = getChatID();
        return cid ? editMessage(cid, messageId, String(text), onSent) : false;
    }

    // Удаление одного сообщения по messageId в указанном чате
    bool deleteMessage(int64_t chatId, int64_t messageId) {
        return _enqueueTx(TxItem::DELETE, chatId, messageId, {}, "", 0);
    }

    // Удаление одного сообщения по messageId в чате по умолчанию
    bool deleteMessage(int64_t messageId) {
        int64_t cid = getChatID();
        return cid ? deleteMessage(cid, messageId) : false;
    }

    // Групповое удаление сообщений (std::vector<int64_t>) в указанном чате
    bool deleteMessages(int64_t chatId, const std::vector<int64_t>& messageIds) {
        return _enqueueTx(TxItem::DELETE_MULTIPLE, chatId, 0, messageIds, "", 0);
    }

    // Групповое удаление сообщений через список инициализации {id1, id2, ...} в указанном чате
    bool deleteMessages(int64_t chatId, std::initializer_list<int64_t> messageIds) {
        return deleteMessages(chatId, std::vector<int64_t>(messageIds));
    }

    // Групповое удаление сообщений (std::vector<int64_t>) в чате по умолчанию
    bool deleteMessages(const std::vector<int64_t>& messageIds) {
        int64_t cid = getChatID();
        return cid ? deleteMessages(cid, messageIds) : false;
    }

    // Групповое удаление сообщений через список инициализации {id1, id2, ...} в чате по умолчанию
    bool deleteMessages(std::initializer_list<int64_t> messageIds) {
        int64_t cid = getChatID();
        return cid ? deleteMessages(cid, std::vector<int64_t>(messageIds)) : false;
    }

    // Проверка, является ли текст командой бота (начинается с command или /command)
    static bool is_command(const String& in, const String& command) {
        return TelegramCore::is_command(in, command);
    }

    // Проверка, входит ли chatId в белый список текущего объекта (whiteList)
    bool isWhitelisted(const int64_t& chatId) const {
        return TelegramCore::isWhitelisted(chatId, getWhiteList());
    }

    // Проверка, входит ли chatId в указанную строку белого списка (список ID через запятую)
    static bool isWhitelisted(const int64_t& chatId, const String& targetWhiteList) {
        return TelegramCore::isWhitelisted(chatId, targetWhiteList);
    }

    // Извлечение первого ID из белого списка текущего объекта (whiteList)
    int64_t extractFirstNumber() const {
        return TelegramCore::extractFirstNumber(getWhiteList());
    }

    // Извлечение первого ID из указанной строки со списком
    static int64_t extractFirstNumber(const String& targetWhiteList) {
        return TelegramCore::extractFirstNumber(targetWhiteList);
    }

    // Проверка новых сообщений (вызывается в loop)
    // Возвращает:
    //  > 0 : число полученных сообщений
    //  < 0 : код ошибки (TgError) при возникновении сбоя
    //    0 : штатная работа / ожидание
    int checkMessage(bool force = false) {
        if (!_started) return 0;
        if (force && !isPaused()) {
            _forcePoll = true;
        }
        tick();
        int ret = _tickStatus;
        _tickStatus = 0; // Сбрасываем разовый статус
        return ret;
    }

    // Главный неблокирующий конечный автомат (FSM)
    void tick() {
        if (!_started) return;
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_useTask && _taskHandle != nullptr) {
            if (xTaskGetCurrentTaskHandle() != _taskHandle) {
                return; // Игнорировать внешний вызов из loop: автомат работает внутри задачи
            }
        }
#endif
        if (WiFi.status() != WL_CONNECTED) {
            if (_client.connected()) _client.stop();
            _state = TG_DISCONNECTED;
            _currentReqType = REQ_NONE;
            if (_lastError != TG_ERR_NO_WIFI) {
                _setError(TG_ERR_NO_WIFI);
            }
            return;
        }
        if (_state == TG_DISCONNECTED) {
            _state = TG_IDLE;
        }

        if (_abortRequested) {
            if (_state == TG_IDLE || _state == TG_DISCONNECTED || _currentReqType == REQ_POLL) {
                _abortRequested = false;
                if (_client.connected()) {
                    _client.stop();
                }
                if (_state != TG_DISCONNECTED) {
                    _state = TG_IDLE;
                }
                _currentReqType = REQ_NONE;
                return;
            }
        }

        switch (_state) {
            case TG_DISCONNECTED:
            case TG_IDLE:
                _handleIdleState();
                break;

            case TG_WAIT_DATA:
                _handleWaitDataState();
                break;

            case TG_READ_HEADERS:
                _handleReadHeadersState();
                break;

            case TG_READ_BODY:
                _handleReadBodyState();
                break;
        }
    }

private:
    enum FsmState {
        TG_DISCONNECTED,
        TG_IDLE,
        TG_WAIT_DATA,
        TG_READ_HEADERS,
        TG_READ_BODY
    };

    enum RequestType {
        REQ_NONE,
        REQ_POLL,
        REQ_TX
    };

    struct TxItem {
        enum Type { SEND, DELETE, DELETE_MULTIPLE, EDIT } type;
        int64_t chatId;
        int64_t messageId;
        std::vector<int64_t> messageIds;
        String text;
        int64_t threadId;
        OnSentCallback onSent;
        uint8_t retries = 0;
    };

    static constexpr uint8_t MAX_TX_RETRIES = 2;
#if defined(ESP8266)
    static constexpr int MAX_BODY_SIZE = 4096;
#else
    static constexpr int MAX_BODY_SIZE = 16384;
#endif
    static constexpr size_t MAX_HEADER_LINE = 512;

    TelegramClient _client;
    String _botToken;
    int64_t _chatId = 0;
    int64_t _threadId = 0;
    CallbackType _callback = nullptr;

    uint8_t _longPollTimeout = 20;   // Базовый таймаут Long Polling
    uint32_t _pollInterval = 10000; // Базовый период short polling
    uint32_t _lastPollEndTime = 0;
    int64_t _lastUpdateId = 0;

    // Интерактивное окно
    uint32_t _interactiveWindow = 0;
    uint8_t _interactiveLongPoll = 20;
    uint32_t _activeUntil = 0;
    bool _wasInteractive = false;

    volatile FsmState _state = TG_IDLE;
    RequestType _currentReqType = REQ_NONE;
    uint8_t _currentPollTimeout = 0;
    uint32_t _requestStartTime = 0;
    uint32_t _readStartTime = 0;
    uint32_t _lastConnectFailTime = 0;
    bool _hasConnectFail = false;
    uint32_t _reconnectBackoffUntil = 0;
    volatile uint32_t _pauseUntil = 0;
    volatile bool _abortRequested = false;

    volatile bool _started = false;
    volatile int _lastError = TG_OK;
    volatile int _tickStatus = 0;
    volatile bool _forcePoll = false;

    // Буферы парсера HTTP
    String _headerLine;
    String _bodyBuffer;
    int _contentLength = -1;
    int _httpStatusCode = 0;
    bool _connectionClose = false;

    std::queue<TxItem> _txQueue;
    const size_t MAX_TX_QUEUE = QUEUE_SIZE;

#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
    bool _useTask = false;
    volatile bool _running = false;
    volatile TaskHandle_t _taskHandle = nullptr;
    mutable SemaphoreHandle_t _txMutex = nullptr;
    mutable SemaphoreHandle_t _cfgMutex = nullptr;

    // Захват мьютекса для очереди исходящих сообщений (ESP32)
    void _lockTx() const {
        if (_txMutex != nullptr) {
            xSemaphoreTake(_txMutex, portMAX_DELAY);
        }
    }

    // Освобождение мьютекса для очереди исходящих сообщений (ESP32)
    void _unlockTx() const {
        if (_txMutex != nullptr) {
            xSemaphoreGive(_txMutex);
        }
    }

    // Захват мьютекса конфигурации бота (ESP32)
    void _lockCfg() const {
        if (_cfgMutex != nullptr) {
            xSemaphoreTake(_cfgMutex, portMAX_DELAY);
        }
    }

    // Освобождение мьютекса конфигурации бота (ESP32)
    void _unlockCfg() const {
        if (_cfgMutex != nullptr) {
            xSemaphoreGive(_cfgMutex);
        }
    }

    // Рабочая функция задачи FreeRTOS на ESP32
    static void _taskWorker(void* param) {
        AsyncTelegramAPI* self = static_cast<AsyncTelegramAPI*>(param);
        while (self->_running) {
            self->tick();

            if (self->_state == TG_IDLE && self->_isQueueEmpty()) {
                vTaskDelay(pdMS_TO_TICKS(10));
            } else {
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
        if (self->_client.connected()) {
            self->_client.stop();
        }
        self->_state = TG_IDLE;
        self->_currentReqType = REQ_NONE;
        self->_taskHandle = nullptr;
        vTaskDelete(NULL);
    }
#else
    // Заглушки мьютексов для одноядерного ESP8266
    void _lockTx() const {}
    void _unlockTx() const {}
    void _lockCfg() const {}
    void _unlockCfg() const {}
#endif

    // Внутренняя проверка активности интерактивного окна (вызывается под _lockCfg)
    bool _isInteractiveUnlocked() const {
        return (_interactiveWindow > 0 && _activeUntil != 0 && (int32_t)(millis() - _activeUntil) < 0);
    }

    // Проверка, пуста ли очередь исходящих сообщений
    bool _isQueueEmpty() const {
        _lockTx();
        bool empty = _txQueue.empty();
        _unlockTx();
        return empty;
    }

    // Очистка очереди исходящих сообщений и уведомление callback о сбросе
    void _clearQueue() {
        while (true) {
            OnSentCallback cb = nullptr;
            _lockTx();
            if (_txQueue.empty()) {
                _unlockTx();
                break;
            }
            cb = std::move(_txQueue.front().onSent);
            _txQueue.pop();
            _unlockTx();
            if (cb) {
                cb(0);
            }
        }
    }

    // Освобождение динамических буферов HTTP-парсера (возврат памяти в кучу)
    void _freeHttpBuffers() {
        _headerLine = String();
        _bodyBuffer = String();
    }

    // Сохранение кода последней ошибки и статуса текущего тика
    void _setError(TgError err) {
        _lastError = err;
        _tickStatus = err;
    }

    // Установка временной задержки (backoff) перед следующими запросами (безопасно к переполнению millis)
    void _setBackoff(uint32_t seconds) {
        if (seconds == 0) {
            _reconnectBackoffUntil = 0;
            return;
        }
        uint32_t until = millis() + (seconds * 1000UL);
        if (until == 0) until = 1;
        _reconnectBackoffUntil = until;
    }

    // Активен ли сейчас backoff
    bool _isBackoffActive() const {
        return (_reconnectBackoffUntil != 0 && (int32_t)(millis() - _reconnectBackoffUntil) < 0);
    }

    // Добавление запроса в очередь исходящих пакетов (отправка, правка, удаление)
    bool _enqueueTx(TxItem::Type type, int64_t chatId, int64_t messageId, 
                    const std::vector<int64_t>& ids, const String& text, 
                    int64_t threadId, OnSentCallback onSent = nullptr) {
        if (!_started) {
            LOG_TELEGRAM_API(println, F("[TG] Bot is stopped! Message dropped."));
            if (onSent) onSent(0);
            return false;
        }
        TxItem item{type, chatId, messageId, ids, text, threadId, std::move(onSent), 0};
        _lockTx();
        if (_txQueue.size() >= MAX_TX_QUEUE) {
            _unlockTx();
            LOG_TELEGRAM_API(println, F("[TG] Tx queue full! Dropping item."));
            _setError(TG_ERR_QUEUE_FULL);
            if (item.onSent) item.onSent(0);
            return false;
        }
        _txQueue.push(std::move(item));
        _unlockTx();
        return true;
    }

    // Проверка и установка безопасного TLS соединения с api.telegram.org:443
    bool _ensureConnected() {
        if (_client.connected()) return true;

        if (_hasConnectFail && (uint32_t)(millis() - _lastConnectFailTime) < 3000UL) {
            return false;
        }

        LOG_TELEGRAM_API(println, F("[TG] Connecting to api.telegram.org:443..."));

#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        bool ok = _client.connect("api.telegram.org", 443, 3000);
#else
        // В BearSSL метод _freeSSL() при каждом stop() сбрасывает _timeout обратно на 15000 мс,
        // поэтому явно выставляем 3000 мс перед каждым connect()
        _client.setTimeout(3000);
        bool ok = _client.connect("api.telegram.org", 443);
#endif
        if (!ok) {
            _lastConnectFailTime = millis();
            _hasConnectFail = true;
            LOG_TELEGRAM_API(println, F("[TG] Connection failed!"));
            _setError(TG_ERR_CONNECTION);
            return false;
        }
        _hasConnectFail = false;
        LOG_TELEGRAM_API(printf_P, PSTR("[TG] TLS connected! Free heap: %lu bytes\n"), (long unsigned int)ESP.getFreeHeap());
        return true;
    }

    // Обработка состояния ожидания (TG_IDLE): отправка очереди или запуск опроса getUpdates
    void _handleIdleState() {
        if (isPaused()) {
            if (_client.connected()) {
                _client.stop();
            }
            return;
        }
        _pauseUntil = 0;

        if (_isBackoffActive()) {
            return;
        }
        _reconnectBackoffUntil = 0;

        // Проверка валидности токена до любых сетевых запросов (и Tx, и Poll)
        _lockCfg();
        bool hasValidToken = (_botToken.length() >= 30);
        _unlockCfg();

        if (!hasValidToken) {
            _setError(TG_ERR_NO_TOKEN);
            return;
        }

        // 1. Приоритет: отправка исходящих сообщений
        if (!_isQueueEmpty()) {
            if (!_ensureConnected()) return;
            if (isPaused()) {
                _client.stop();
                return;
            }
            _sendTxRequest();
            return;
        }

        // 2. Опрос входящих сообщений
        _lockCfg();
        bool activeWindow = _isInteractiveUnlocked();
        bool expiredInteractive = (_wasInteractive && !activeWindow);
        if (!activeWindow && _activeUntil != 0) {
            _activeUntil = 0;
        }
        if (expiredInteractive) {
            _wasInteractive = false;
        } else if (activeWindow) {
            _wasInteractive = true;
        }
        uint8_t effectiveLongPoll = activeWindow ? _interactiveLongPoll : _longPollTimeout;
        uint32_t pollInterval = _pollInterval;
        _unlockCfg();

        if (expiredInteractive) {
            LOG_TELEGRAM_API(println, F("[TG] Interactive window expired. Returning to base polling mode."));
        }

        bool readyToPoll = false;
        if (_forcePoll) {
            readyToPoll = true;
            _forcePoll = false;
        } else if (effectiveLongPoll > 0) {
            if (millis() - _lastPollEndTime >= 10) {
                readyToPoll = true;
            }
        } else if (pollInterval > 0) {
            if (_lastPollEndTime == 0 || millis() - _lastPollEndTime >= pollInterval) {
                readyToPoll = true;
            }
        }

        if (readyToPoll) {
            if (!_ensureConnected()) {
                if (pollInterval > 3000) {
                    _lastPollEndTime = millis() - pollInterval + 3000;
                }
                return;
            }
            if (isPaused()) {
                _client.stop();
                return;
            }
            _sendPollRequest(effectiveLongPoll);
        }
    }

    // Извлечение следующего элемента из очереди и запуск HTTP POST запроса
    void _sendTxRequest() {
        TxItem item;
        _lockTx();
        if (!_txQueue.empty()) {
            item = _txQueue.front();
        } else {
            _unlockTx();
            return;
        }
        _unlockTx();

        String payload;
        const __FlashStringHelper* method = nullptr;

        if (item.type == TxItem::SEND) {
            method = F("sendMessage");
            int64_t tid = (item.threadId > 0) ? item.threadId : getThreadID();
            payload = TelegramCore::buildSendMessagePayload(item.chatId, item.text.c_str(), tid);
        } else if (item.type == TxItem::EDIT) {
            method = F("editMessageText");
            payload = TelegramCore::buildEditMessagePayload(item.chatId, item.messageId, item.text.c_str());
        } else if (item.type == TxItem::DELETE) {
            method = F("deleteMessage");
            payload = TelegramCore::buildDeleteMessagePayload(item.chatId, item.messageId);
        } else if (item.type == TxItem::DELETE_MULTIPLE) {
            method = F("deleteMessages");
            payload = TelegramCore::buildDeleteMessagesPayload(item.chatId, item.messageIds);
        }

        LOG_TELEGRAM_API(print, F("[TG] -> Sending "));
        LOG_TELEGRAM_API(print, method);
        LOG_TELEGRAM_API(printf_P, PSTR(" to chat %lld (len %d)\n"), 
                         (long long)item.chatId, (int)payload.length());

        _currentReqType = REQ_TX;
        if (!_sendHttpRequest(method, payload)) {
            _setError(TG_ERR_CONNECTION);
            _handleTxFailure(true);
            _currentReqType = REQ_NONE;
            _state = TG_IDLE;
            return;
        }
        _requestStartTime = millis();
        _state = TG_WAIT_DATA;
    }

    // Формирование и отправка запроса getUpdates (Long Polling / Short Polling)
    void _sendPollRequest(uint8_t longPollTimeout) {
#if defined(ESP8266)
        constexpr uint8_t pollLimit = 2;
#else
        constexpr uint8_t pollLimit = 5;
#endif
        String payload = TelegramCore::buildGetUpdatesPayload(_lastUpdateId + 1, pollLimit, longPollTimeout);
        LOG_TELEGRAM_API(printf_P, PSTR("[TG] -> Sending getUpdates (offset: %lld, timeout: %d)\n"), 
                         (long long)(_lastUpdateId + 1), (int)longPollTimeout);
        _currentPollTimeout = longPollTimeout;
        _currentReqType = REQ_POLL;
        if (!_sendHttpRequest(F("getUpdates"), payload)) {
            _setError(TG_ERR_CONNECTION);
            _lastPollEndTime = millis();
            _currentReqType = REQ_NONE;
            _state = TG_IDLE;
            return;
        }
        _requestStartTime = millis();
        _state = TG_WAIT_DATA;
    }

    // Отправка сформированного HTTP POST пакета на сервер Telegram
    bool _sendHttpRequest(const __FlashStringHelper* method, const String& payload) {
        bool moreTxQueued = (_currentReqType == REQ_TX) && (getQueueSize() > 1);
        _lockCfg();
        String token = _botToken;
        bool keepAlive = (_currentReqType == REQ_POLL)
                         ? (_currentPollTimeout > 0)
                         : (_longPollTimeout > 0 || _isInteractiveUnlocked() || moreTxQueued);
        _unlockCfg();

        String req;
        req.reserve(256 + payload.length());
        req += F("POST /bot");
        req += token;
        req += F("/");
        req += method;
        req += F(" HTTP/1.1\r\nHost: api.telegram.org\r\nContent-Type: application/json\r\n");

        if (keepAlive) {
            req += F("Connection: keep-alive\r\n");
        } else {
            req += F("Connection: close\r\n");
        }

        req += F("Content-Length: ");
        req += String(payload.length());
        req += F("\r\n\r\n");
        req += payload;

        size_t written = _client.print(req);
        _client.flush();

        _headerLine = "";
        _headerLine.reserve(128);
        _bodyBuffer = String();
        _contentLength = -1;
        _httpStatusCode = 0;
        _connectionClose = false;

        if (written < req.length()) {
            LOG_TELEGRAM_API(println, F("[TG] Write failed (stale/closed socket)! Closing socket."));
            _client.stop();
            _freeHttpBuffers();
            return false;
        }
        return true;
    }

    // Ожидание ответа от сервера Telegram (WAIT_DATA) с контролем таймаутов
    void _handleWaitDataState() {
        if (_currentReqType == REQ_POLL && !_isQueueEmpty()) {
            LOG_TELEGRAM_API(println, F("[TG] Tx queued during poll. Aborting poll for urgent Tx."));
            _client.stop();
            _state = TG_IDLE;
            _currentReqType = REQ_NONE;
            return;
        }

        if (!_client.connected() && !_client.available()) {
            LOG_TELEGRAM_API(println, F("[TG] Connection dropped by server while waiting for response."));
            _client.stop();
            _state = TG_IDLE;
            if (_currentReqType == REQ_POLL) {
                _lastPollEndTime = millis();
            }
            _setError(TG_ERR_CONNECTION);
            _handleTxFailure(true);
            _currentReqType = REQ_NONE;
            return;
        }

        uint32_t waitTimeout = (_currentReqType == REQ_POLL && _currentPollTimeout > 0)
                               ? ((_currentPollTimeout + 10) * 1000UL)
                               : 10000UL;

        if (millis() - _requestStartTime > waitTimeout) {
            LOG_TELEGRAM_API(println, F("[TG] Request timeout! Closing socket."));
            _client.stop();
            _state = TG_IDLE;
            if (_currentReqType == REQ_POLL) {
                _lastPollEndTime = millis();
            }
            _setError(TG_ERR_TIMEOUT);
            _handleTxFailure(true);
            _currentReqType = REQ_NONE;
            return;
        }

        if (_client.available() == 0) {
            return;
        }

        _readStartTime = millis();
        _state = TG_READ_HEADERS;
        _handleReadHeadersState();
    }

    // Построчное чтение и парсинг HTTP-заголовков ответа сервера (READ_HEADERS)
    void _handleReadHeadersState() {
        while (_client.available()) {
            int ch = _client.read();
            if (ch < 0) break;
            char c = (char)ch;
            if (_headerLine.length() < MAX_HEADER_LINE) {
                _headerLine += c;
            }
            if (c == '\n') {
                const char* line = _headerLine.c_str();
                if (strncasecmp(line, "HTTP/1.", 7) == 0) {
                    const char* sp = strchr(line, ' ');
                    if (sp) {
                        _httpStatusCode = atoi(sp + 1);
                    }
                } else if (strncasecmp(line, "Content-Length:", 15) == 0) {
                    const char* val = line + 15;
                    while (*val == ' ' || *val == '\t') ++val;
                    if (*val >= '0' && *val <= '9') {
                        _contentLength = atoi(val);
                    }
                } else if (strncasecmp(line, "Connection:", 11) == 0) {
                    const char* val = line + 11;
                    while (*val == ' ' || *val == '\t') ++val;
                    if (strncasecmp(val, "close", 5) == 0) {
                        _connectionClose = true;
                    }
                } else if (_headerLine == F("\r\n") || _headerLine == F("\n")) {
                    _headerLine = String(); // Возвращаем буфер заголовков в кучу до выделения буфера тела
                    _bodyBuffer = "";
                    if (_contentLength > MAX_BODY_SIZE) {
                        LOG_TELEGRAM_API(printf_P, PSTR("[TG] Response too large (%d > %d)! Closing socket.\n"), _contentLength, MAX_BODY_SIZE);
                        _client.stop();
                        _freeHttpBuffers();
                        _state = TG_IDLE;
                        if (_currentReqType == REQ_POLL) {
                            _lastPollEndTime = millis();
                        }
                        _setError(TG_ERR_PARSE);
                        _handleTxFailure(false);
                        _currentReqType = REQ_NONE;
                        return;
                    }
                    if (_contentLength > 0) {
                        if (!_bodyBuffer.reserve((unsigned int)_contentLength + 1)) {
                            LOG_TELEGRAM_API(printf_P, PSTR("[TG] OOM reserving body buffer (%d B)!\n"), _contentLength);
                            _client.stop();
                            _freeHttpBuffers();
                            _state = TG_IDLE;
                            if (_currentReqType == REQ_POLL) {
                                _lastPollEndTime = millis();
                            }
                            _setError(TG_ERR_PARSE);
                            _handleTxFailure(true);
                            _currentReqType = REQ_NONE;
                            return;
                        }
                    }
                    _state = TG_READ_BODY;
                    _handleReadBodyState();
                    return;
                }
                _headerLine = "";
            }
        }

        if (!_client.connected() && !_client.available()) {
            LOG_TELEGRAM_API(println, F("[TG] Connection dropped while reading headers!"));
            _client.stop();
            _freeHttpBuffers();
            _state = TG_IDLE;
            if (_currentReqType == REQ_POLL) {
                _lastPollEndTime = millis();
            }
            _setError(TG_ERR_READ_TIMEOUT);
            _handleTxFailure(true);
            _currentReqType = REQ_NONE;
            return;
        }

        if (millis() - _readStartTime > 10000UL) {
            LOG_TELEGRAM_API(println, F("[TG] Headers read timeout!"));
            _client.stop();
            _freeHttpBuffers();
            _state = TG_IDLE;
            if (_currentReqType == REQ_POLL) {
                _lastPollEndTime = millis();
            }
            _setError(TG_ERR_READ_TIMEOUT);
            _handleTxFailure(true);
            _currentReqType = REQ_NONE;
        }
    }

    // Блочное чтение тела ответа HTTP (READ_BODY) до Content-Length
    void _handleReadBodyState() {
        char chunk[128];
        while (_client.available() && (_contentLength < 0 || (int)_bodyBuffer.length() < _contentLength)) {
            int avail = _client.available();
            int toRead = (avail < (int)sizeof(chunk)) ? avail : (int)sizeof(chunk);
            if (_contentLength >= 0) {
                int rem = _contentLength - (int)_bodyBuffer.length();
                if (toRead > rem) toRead = rem;
            } else {
                int rem = MAX_BODY_SIZE - (int)_bodyBuffer.length();
                if (rem <= 0) {
                    LOG_TELEGRAM_API(println, F("[TG] Body exceeded MAX_BODY_SIZE! Closing socket."));
                    _client.stop();
                    _freeHttpBuffers();
                    _state = TG_IDLE;
                    if (_currentReqType == REQ_POLL) {
                        _lastPollEndTime = millis();
                    }
                    _setError(TG_ERR_PARSE);
                    _handleTxFailure(false);
                    _currentReqType = REQ_NONE;
                    return;
                }
                if (toRead > rem) toRead = rem;
            }

            int n = _client.read((uint8_t*)chunk, (size_t)toRead);
            if (n <= 0) break;
            if (!_bodyBuffer.concat(chunk, (unsigned int)n)) {
                LOG_TELEGRAM_API(println, F("[TG] OOM while reading body! Closing socket."));
                _client.stop();
                _freeHttpBuffers();
                _state = TG_IDLE;
                if (_currentReqType == REQ_POLL) {
                    _lastPollEndTime = millis();
                }
                _setError(TG_ERR_PARSE);
                _handleTxFailure(true);
                _currentReqType = REQ_NONE;
                return;
            }
        }

        bool complete = false;
        if (_contentLength >= 0) {
            complete = ((int)_bodyBuffer.length() >= _contentLength);
        } else {
            complete = !_client.connected();
        }

        if (!complete) {
            if (millis() - _readStartTime > 10000UL) {
                LOG_TELEGRAM_API(println, F("[TG] Body read timeout!"));
                _client.stop();
                _freeHttpBuffers();
                _state = TG_IDLE;
                if (_currentReqType == REQ_POLL) {
                    _lastPollEndTime = millis();
                }
                _setError(TG_ERR_READ_TIMEOUT);
                _handleTxFailure(true);
                _currentReqType = REQ_NONE;
                return;
            }
            return;
        }

        _parseResponseBody();
        _freeHttpBuffers();

        // Закрываем сокет, если активна пауза, нет ожидающих Tx и следующий режим - Short Polling,
        // либо если сервер запросил закрытие
        _lockCfg();
        bool nextIsLongPoll = !isPaused() && (_isInteractiveUnlocked() || (_longPollTimeout > 0));
        _unlockCfg();
        bool keepOpen = (nextIsLongPoll || (!isPaused() && !_isQueueEmpty()));
        if (!keepOpen || _connectionClose || !_client.connected()) {
            _client.stop();
        }

        _state = TG_IDLE;
        if (_currentReqType == REQ_POLL) {
            _lastPollEndTime = millis();
        }
        _currentReqType = REQ_NONE;
    }

    // Парсинг JSON-тела ответа сервера и диспетчеризация результатов
    void _parseResponseBody() {
        LOG_TELEGRAM_API(printf_P, PSTR("[TG] <- HTTP %d, Content-Length: %d\n"), _httpStatusCode, _contentLength);

        if (_httpStatusCode == 200) {
            JsonDocument doc;
            DeserializationError err = deserializeJson(doc, _bodyBuffer);
            if (!err && doc[F("ok")].as<bool>()) {
                _lastError = TG_OK;
                if (_currentReqType == REQ_POLL) {
                    _processUpdates(doc);
                } else if (_currentReqType == REQ_TX) {
                    LOG_TELEGRAM_API(println, F("[TG] Tx sent successfully!"));
                    int64_t newMsgId = 0;
                    JsonObject resObj = doc[F("result")];
                    if (resObj && resObj[F("message_id")]) {
                        newMsgId = resObj[F("message_id")].as<int64_t>();
                        LOG_TELEGRAM_API(printf_P, PSTR("[TG] Sent message ID: %lld\n"), (long long)newMsgId);
                    }
                    OnSentCallback cb = nullptr;
                    _lockTx();
                    if (!_txQueue.empty()) {
                        cb = std::move(_txQueue.front().onSent);
                        _txQueue.pop();
                    }
                    _unlockTx();
                    if (cb) {
                        cb(newMsgId);
                    }
                }
            } else if (err) {
                LOG_TELEGRAM_API(printf_P, PSTR("[TG] JSON parse error: %s\n"), err.c_str());
                _connectionClose = true;
                _setBackoff(3);
                _setError(TG_ERR_PARSE);
                _handleTxFailure(false);
            } else {
#if defined(DEBUG) || defined(TG_DEBUG)
                int errCode = doc[F("error_code")] | 0;
                const char* desc = doc[F("description")] | "API error";
                LOG_TELEGRAM_API(printf_P, PSTR("[TG] API error %d: %s\n"), errCode, desc);
#endif
                if (_currentReqType == REQ_POLL) {
                    _setBackoff(5);
                }
                _setError(TG_ERR_API);
                _handleTxFailure(false);
            }
        } else if (_httpStatusCode == 429) {
            JsonDocument errDoc;
            deserializeJson(errDoc, _bodyBuffer);
            int retryAfter = errDoc[F("parameters")][F("retry_after")] | 5;
            if (retryAfter < 1) retryAfter = 5;
            _setBackoff((uint32_t)retryAfter);
            LOG_TELEGRAM_API(printf_P, PSTR("[TG] Rate limit 429! Backoff for %d seconds\n"), retryAfter);
            _setError(TG_ERR_RATE_LIMIT);
            _handleTxFailure(true);
        } else {
            LOG_TELEGRAM_API(printf_P, PSTR("[TG] HTTP error: %d, body: %s\n"), _httpStatusCode, _bodyBuffer.c_str());
            bool isServerErr = (_httpStatusCode >= 500);
            if (isServerErr || _httpStatusCode == 401 || _httpStatusCode == 409 || _currentReqType == REQ_POLL) {
                _setBackoff(5);
            }
            _setError(TG_ERR_HTTP);
            _handleTxFailure(isServerErr);
        }
    }

    // Обработка сбоя доставки Tx: повтор при временной ошибке или удаление с вызовом onSent(0)
    void _handleTxFailure(bool retryable) {
        OnSentCallback cb = nullptr;
        bool willRetry = false;
        _lockTx();
        if (_currentReqType == REQ_TX && !_txQueue.empty()) {
            if (retryable && _txQueue.front().retries < MAX_TX_RETRIES) {
                _txQueue.front().retries++;
                willRetry = true;
            } else {
                cb = std::move(_txQueue.front().onSent);
                _txQueue.pop();
            }
        }
        _unlockTx();
        if (willRetry) {
            LOG_TELEGRAM_API(println, F("[TG] Tx failed (transient), will retry..."));
        } else if (cb) {
            cb(0); // 0 = ошибка доставки
        }
    }

    // Разбор массива updates ответа getUpdates, фильтрация и вызов пользовательского callback
    void _processUpdates(JsonDocument& doc) {
        int receivedCount = 0;
        JsonArray updates = doc[F("result")].as<JsonArray>();
        for (JsonObject update : updates) {
            int64_t updateId = update[F("update_id")].as<int64_t>();
            if (updateId >= _lastUpdateId) {
                _lastUpdateId = updateId;
            }

            JsonObject message = update[F("message")];
            if (message) {
                int64_t chatId = message[F("chat")][F("id")].as<int64_t>();

                // Проверка строгого режима (strict):
                // Если strict == true, сообщение разрешается только если оно пришло от чата по умолчанию (_chatId)
                // или входит в белый список (whiteList). Если strict == false, принимаются сообщения от всех.
                _lockCfg();
                bool strictMode = strict;
                int64_t defaultChatId = _chatId;
                String wl = strictMode ? whiteList : String();
                _unlockCfg();

                if (strictMode) {
                    bool allowed = (defaultChatId != 0 && chatId == defaultChatId);
                    if (!allowed && wl.length() > 0) {
                        allowed = TelegramCore::isWhitelisted(chatId, wl);
                    }
                    if (!allowed) {
                        continue;
                    }
                }

                const char* textPtr = message[F("text")].as<const char*>();
                if (!textPtr || !*textPtr) {
                    textPtr = message[F("caption")].as<const char*>();
                }
                if (!textPtr || !*textPtr) {
                    continue;
                }

                const char* fromPtr = message[F("from")][F("first_name")].as<const char*>();

                TResult res;
                res.chatId = chatId;
                res.messageId = message[F("message_id")].as<int64_t>();
                res.threadId = message[F("message_thread_id")] | (int64_t)0;
                res.text = textPtr;
                res.from = fromPtr ? fromPtr : "";

                LOG_TELEGRAM_API(printf_P, PSTR("[TG] Update %lld from %s (Chat %lld, Thread %lld): %s\n"),
                                 (long long)updateId, res.from.c_str(), 
                                 (long long)chatId, (long long)res.threadId, res.text.c_str());

                receivedCount++;

                // Продление активного интерактивного окна и снятие копии callback
                _lockCfg();
                if (_interactiveWindow > 0) {
                    uint32_t until = millis() + (_interactiveWindow * 1000UL);
                    if (until == 0) until = 1;
                    _activeUntil = until;
                    LOG_TELEGRAM_API(printf_P, PSTR("[TG] Interactive window extended for %lu sec.\n"), (long unsigned int)_interactiveWindow);
                }
                CallbackType cb = _callback;
                _unlockCfg();

                if (cb) {
                    String reply = cb(res);
                    if (reply.length() > 0) {
                        // Ответ отправляется в тот же тред, откуда пришла команда
                        sendMessage(chatId, reply, res.threadId);
                    }
                }
            }
        }
        if (receivedCount > 0) {
            _tickStatus = (_tickStatus > 0) ? (_tickStatus + receivedCount) : receivedCount;
        }
    }
};

#ifdef LOG_TELEGRAM_API
#undef LOG_TELEGRAM_API
#endif

#endif // ASYNC_TELEGRAM_API_H
