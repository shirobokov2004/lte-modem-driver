#include "lte_modem.hpp"

#include <algorithm>
#include <cstdlib>
#include <istream>
#include <thread>

// ---------------------------------------------------------------------------

LteModem::LteModem(asio::io_context& io, Config cfg)
    : io_(io)
    , port_(io)
    , strand_(io.get_executor())
    , cmdTimer_(io)
    , pollTimer_(io)
    , cfg_(std::move(cfg))
{}

LteModem::~LteModem() = default;

std::string_view LteModem::stateName(State s) {
    switch (s) {
        case State::Off:         return "Off";
        case State::Handshake:   return "Handshake";
        case State::SimReady:    return "SimReady";
        case State::Registering: return "Registering";
        case State::Dialing:     return "Dialing";
        case State::Online:      return "Online";
        case State::Error:       return "Error";
    }
    return "?";
}

void LteModem::start() {
    auto self = shared_from_this();
    asio::post(strand_, [this, self] {
        stopped_ = false;
        openPort();
    });
}

void LteModem::stop() {
    auto self = shared_from_this();
    asio::post(strand_, [this, self] {
        stopped_ = true;
        cmdTimer_.cancel();
        pollTimer_.cancel();
        std::error_code ec;
        port_.cancel(ec);
        port_.close(ec);
        setState(State::Off);
    });
}

// ---------------------------------------------------------------------------
// Транспорт
// ---------------------------------------------------------------------------

void LteModem::openPort() {
    std::error_code ec;
    port_.open(cfg_.uartDevice, ec);
    if (ec) return fail("open " + cfg_.uartDevice + ": " + ec.message());

    port_.set_option(asio::serial_port::baud_rate(cfg_.baud), ec);
    port_.set_option(asio::serial_port::character_size(8), ec);
    port_.set_option(asio::serial_port::parity(asio::serial_port::parity::none), ec);
    port_.set_option(asio::serial_port::stop_bits(asio::serial_port::stop_bits::one), ec);
    port_.set_option(asio::serial_port::flow_control(asio::serial_port::flow_control::none), ec);

    readLoop();
    setState(State::Handshake);
    stepHandshake(0);
}

void LteModem::readLoop() {
    auto self = shared_from_this();
    asio::async_read_until(port_, rx_, "\r\n",
        asio::bind_executor(strand_,
            [this, self](std::error_code ec, std::size_t /*n*/) {
                if (ec) {
                    if (!stopped_) fail("uart read: " + ec.message());
                    return;
                }
                std::istream is(&rx_);
                std::string line;
                std::getline(is, line);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) onLine(line);
                readLoop();
            }));
}

bool LteModem::isFinalResult(const std::string& l) {
    return l == "OK" || l == "NO CARRIER" || l == "NO DIALTONE"
        || l.rfind("ERROR", 0) == 0          // в т.ч. "ERROR: 902" (повторная активация)
        || l.rfind("+CME ERROR", 0) == 0 || l.rfind("+CMS ERROR", 0) == 0;
}

void LteModem::onLine(const std::string& l) {
    if (current_) {
        if (isFinalResult(l)) { finishPending(l == "OK"); return; }
        if (l == current_->cmd) return;                    // эхо (до ATE0)
        current_->lines.push_back(l);                      // данные ответа
        return;
    }
    handleUrc(l);   // нет активной команды — асинхронное событие модема
}

void LteModem::handleUrc(const std::string& l) {
    if (l.rfind("+CREG:", 0) == 0 || l.rfind("+CEREG:", 0) == 0) {
        bool reg = l.find(",1") != std::string::npos || l.find(",5") != std::string::npos;
        if (reg && state_ == State::Registering) stepDial();
        return;
    }
    if (l == "NO CARRIER") {
        if (state_ == State::Online || state_ == State::Dialing)
            restart("data call dropped (NO CARRIER)");
        return;
    }
    // URC USB network card: $MYURCUSBACT: <channel>,<type>[,"<ip>"]
    if (l.rfind("$MYURCUSBACT:", 0) == 0) {
        bool connected = l.find(",1") != std::string::npos;
        if (!connected && (state_ == State::Online || state_ == State::Dialing))
            restart("usb net disconnected ($MYURCUSBACT)");
        return;
    }
    if (l == "RDY" || l == "+CPIN: READY") {
        restart("modem rebooted (" + l + ")");
        return;
    }
}

// ---------------------------------------------------------------------------
// Очередь команд: на линии всегда не больше одной команды
// ---------------------------------------------------------------------------

void LteModem::sendAt(std::string cmd,
                      std::function<void(bool, std::vector<std::string>)> cb,
                      std::chrono::milliseconds timeout) {
    auto self = shared_from_this();
    asio::post(strand_,
        [this, self, cmd = std::move(cmd), cb = std::move(cb), timeout]() mutable {
            if (!stopped_) enqueue(std::move(cmd), std::move(cb), timeout);
        });
}

void LteModem::enqueue(std::string cmd,
                       std::function<void(bool, std::vector<std::string>)> cb,
                       std::chrono::milliseconds timeout) {
    queue_.push_back(Pending{std::move(cmd), {}, std::move(cb), timeout});
    pumpQueue();
}

void LteModem::pumpQueue() {
    if (current_ || queue_.empty() || stopped_) return;

    current_ = std::make_unique<Pending>(std::move(queue_.front()));
    queue_.pop_front();

    auto self = shared_from_this();
    std::string wire = current_->cmd + "\r\n";
    asio::async_write(port_, asio::buffer(wire),
        asio::bind_executor(strand_,
            [this, self](std::error_code ec, std::size_t /*n*/) {
                if (ec) finishPending(false);
            }));
    armTimeout();
}

void LteModem::armTimeout() {
    auto self = shared_from_this();
    cmdTimer_.expires_after(current_->timeout);
    cmdTimer_.async_wait(asio::bind_executor(strand_,
        [this, self](std::error_code ec) {
            if (!ec && current_) finishPending(false);   // таймаут команды
        }));
}

void LteModem::finishPending(bool ok) {
    cmdTimer_.cancel();
    auto p = std::move(current_);
    if (p && p->cb) p->cb(ok, p->lines);
    pumpQueue();
}

// ---------------------------------------------------------------------------
// Автомат подключения
// ---------------------------------------------------------------------------

void LteModem::setState(State s, std::string_view info) {
    state_ = s;
    if (stateCb_) stateCb_(s, info);
}

void LteModem::stepHandshake(int attempt) {
    auto self = shared_from_this();
    sendAt("AT", [this, self, attempt](bool ok, std::vector<std::string>) {
        if (stopped_) return;
        if (!ok) {
            if (attempt + 1 >= cfg_.handshakeMaxAttempts)
                return fail("no AT response from modem");
            pollTimer_.expires_after(cfg_.handshakeRetry);
            pollTimer_.async_wait(asio::bind_executor(strand_,
                [this, self, attempt](std::error_code ec) {
                    if (!ec && !stopped_ && state_ == State::Handshake)
                        stepHandshake(attempt + 1);
                }));
            return;
        }
        sendAt("ATE0", [this, self](bool ok, std::vector<std::string>) {
            if (stopped_) return;
            if (!ok) return fail("ATE0 failed");
            stepSim();
        }, cfg_.cmdTimeout);
    }, cfg_.cmdTimeout);
}

void LteModem::stepSim() {
    setState(State::SimReady);
    auto self = shared_from_this();
    sendAt("AT+CPIN?", [this, self](bool ok, std::vector<std::string> lines) {
        if (stopped_) return;
        bool ready = ok && std::any_of(lines.begin(), lines.end(),
            [](const std::string& l) { return l.find("READY") != std::string::npos; });
        if (!ready) return fail("SIM not ready");
        setState(State::Registering);
        stepRegister();
    }, cfg_.cmdTimeout);
}

void LteModem::stepRegister() {
    auto self = shared_from_this();
    sendAt("AT+CEREG?", [this, self](bool ok, std::vector<std::string> lines) {
        if (stopped_) return;
        bool reg = false;
        if (ok)
            for (const auto& l : lines)
                if (l.find(",1") != std::string::npos || l.find(",5") != std::string::npos)
                    reg = true;   // home network или roaming
        if (reg) {
            sendAt("AT+CGDCONT=1,\"IP\",\"" + cfg_.apn + "\"",
                [this, self](bool ok2, std::vector<std::string>) {
                    if (stopped_) return;
                    if (!ok2) return fail("CGDCONT (set APN) failed");
                    stepDial();
                }, cfg_.cmdTimeout);
        } else {
            pollTimer_.expires_after(cfg_.regPoll);
            pollTimer_.async_wait(asio::bind_executor(strand_,
                [this, self](std::error_code ec) {
                    if (!ec && !stopped_ && state_ == State::Registering)
                        stepRegister();
                }));
        }
    }, cfg_.cmdTimeout);
}

void LteModem::stepDial() {
    if (state_ == State::Dialing || state_ == State::Online) return;  // уже звоним
    setState(State::Dialing);
    auto self = shared_from_this();
    sendAt(cfg_.dialCommand,
        [this, self](bool ok, std::vector<std::string>) {
            if (stopped_) return;
            if (ok) enterOnline();
            else fail("dial failed: " + cfg_.dialCommand);
        }, cfg_.dialTimeout);
}

void LteModem::enterOnline() {
    setState(State::Online, "data call up");
    watchdogFailures_ = 0;

    // data-plane: адрес на usb0 получает система, модему это не нужно
    if (!cfg_.dhcpCommand.empty()) {
        std::string cmd = cfg_.dhcpCommand;
        std::thread([cmd] { std::system(cmd.c_str()); }).detach();
    }
    startWatchdog();
}

void LteModem::startWatchdog() {
    if (state_ != State::Online || stopped_) return;
    auto self = shared_from_this();
    pollTimer_.expires_after(cfg_.watchdogPeriod);
    pollTimer_.async_wait(asio::bind_executor(strand_,
        [this, self](std::error_code ec) {
            if (ec || stopped_ || state_ != State::Online) return;
            sendAt("AT+CSQ", [this, self](bool ok, std::vector<std::string> lines) {
                if (stopped_ || state_ != State::Online) return;
                if (!ok) {
                    if (++watchdogFailures_ >= cfg_.watchdogMaxFailures) {
                        restart("watchdog: modem not responding");
                        return;
                    }
                } else {
                    watchdogFailures_ = 0;
                    for (const auto& l : lines) {
                        if (l.rfind("+CSQ:", 0) == 0) {
                            int rssi = std::atoi(l.c_str() + 5);   // "+CSQ: 21,99"
                            if (signalCb_) signalCb_(rssi);
                        }
                    }
                }
                startWatchdog();
            }, cfg_.cmdTimeout);
        }));
}

void LteModem::restart(const std::string& why) {
    if (stopped_) return;
    watchdogFailures_ = 0;
    cmdTimer_.cancel();
    if (current_) {
        auto p = std::move(current_);
        if (p->cb) p->cb(false, p->lines);
    }
    queue_.clear();
    setState(State::Handshake, why);
    stepHandshake(0);
}

void LteModem::fail(const std::string& why) {
    if (stopped_) return;
    setState(State::Error, why);
    // автоматический перезапуск автомата через паузу
    auto self = shared_from_this();
    pollTimer_.expires_after(std::chrono::seconds(5));
    pollTimer_.async_wait(asio::bind_executor(strand_,
        [this, self](std::error_code ec) {
            if (!ec && !stopped_ && state_ == State::Error) {
                setState(State::Handshake, "retry after error");
                stepHandshake(0);
            }
        }));
}
