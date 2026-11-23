#pragma once

// LteModem — асинхронный драйвер LTE-модуля Neoway N723-EA.
// Управление (AT-команды) — по UART через standalone Asio.
// Данные идут через usb0 (RNDIS) средствами ядра Linux;
// этот класс только инициирует дозвон и следит за состоянием.

#include <asio.hpp>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class LteModem : public std::enable_shared_from_this<LteModem> {
public:
    enum class State { Off, Handshake, SimReady, Registering, Dialing, Online, Error };

    struct Config {
        std::string uartDevice  = "/dev/serial0";
        unsigned int baud       = 115200;
        std::string apn         = "internet";            // APN оператора
        // Дозвон: активация USB network card (RNDIS usb0), канал 0.
        // По мануалу N723-EA: AT$MYUSBNETACT=<channel>,<action>,
        // APN должен быть задан заранее через AT+CGDCONT.
        std::string dialCommand = "AT$MYUSBNETACT=0,1";
        // Команда получения адреса на usb0; пустая строка — не выполнять (тесты)
        std::string dhcpCommand = "dhclient usb0 || udhcpc -i usb0 -q -n";

        std::chrono::milliseconds cmdTimeout{5000};
        std::chrono::milliseconds dialTimeout{30000};
        std::chrono::milliseconds handshakeRetry{1000};
        int handshakeMaxAttempts = 10;
        std::chrono::milliseconds regPoll{2000};
        std::chrono::milliseconds watchdogPeriod{30000};
        int watchdogMaxFailures = 3;
    };

    using StateFn  = std::function<void(State, std::string_view info)>;
    using SignalFn = std::function<void(int rssi)>;    // 0..31, 99 = неизвестно

    LteModem(asio::io_context& io, Config cfg);
    ~LteModem();

    // Объект обязательно создавать через std::make_shared.
    void start();   // открыть порт и запустить автомат подключения
    void stop();    // остановить автомат и закрыть порт

    State state() const { return state_; }
    static std::string_view stateName(State s);

    // Колбэки вызываются в потоке io_context (strand) — не блокируйте их.
    void onState(StateFn f)  { stateCb_  = std::move(f); }
    void onSignal(SignalFn f){ signalCb_ = std::move(f); }

    // Произвольная AT-команда снаружи (SMS и т.п.) — встаёт в общую очередь.
    void sendAt(std::string cmd,
                std::function<void(bool ok, std::vector<std::string> reply)> cb,
                std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

private:
    struct Pending {
        std::string cmd;
        std::vector<std::string> lines;                       // строки ответа (+CSQ: ...)
        std::function<void(bool, std::vector<std::string>)> cb;
        std::chrono::milliseconds timeout;
    };

    // --- транспорт ---
    void openPort();
    void readLoop();
    void onLine(const std::string& line);
    static bool isFinalResult(const std::string& l);
    void handleUrc(const std::string& l);

    // --- очередь команд ---
    void enqueue(std::string cmd,
                 std::function<void(bool, std::vector<std::string>)> cb,
                 std::chrono::milliseconds timeout);
    void pumpQueue();
    void finishPending(bool ok);
    void armTimeout();

    // --- автомат подключения ---
    void setState(State s, std::string_view info = {});
    void stepHandshake(int attempt);
    void stepSim();
    void stepRegister();
    void stepDial();
    void enterOnline();
    void startWatchdog();
    void restart(const std::string& why);
    void fail(const std::string& why);

    asio::io_context&  io_;
    asio::serial_port  port_;
    asio::strand<asio::io_context::executor_type> strand_;
    asio::steady_timer cmdTimer_;
    asio::steady_timer pollTimer_;
    asio::streambuf    rx_;

    Config cfg_;
    State  state_ = State::Off;

    std::deque<Pending>      queue_;
    std::unique_ptr<Pending> current_;

    int  watchdogFailures_ = 0;
    bool stopped_          = false;

    StateFn  stateCb_;
    SignalFn signalCb_;
};
