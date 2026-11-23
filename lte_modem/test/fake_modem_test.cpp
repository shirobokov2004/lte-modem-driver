// fake_modem_test — тест LteModem без железа (только Linux).
// Создаёт пару псевдотерминалов: LteModem подключается к slave,
// поток-«модем» отвечает на AT-команды со стороны master.
// Прогон автомата до состояния Online = PASS.

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <termios.h>
#include <thread>
#include <unistd.h>

#include "lte_modem.hpp"

static int openPtmxPair(std::string& slavePath) {
    int master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return -1;
    if (::grantpt(master) != 0 || ::unlockpt(master) != 0) {
        ::close(master);
        return -1;
    }
    char* name = ::ptsname(master);
    if (!name) {
        ::close(master);
        return -1;
    }
    slavePath = name;
    return master;
}

static std::string fakeReply(const std::string& cmd) {
    if (cmd == "AT")                                  return "OK\r\n";
    if (cmd == "ATE0")                                return "OK\r\n";
    if (cmd == "AT+CPIN?")                            return "+CPIN: READY\r\nOK\r\n";
    if (cmd == "AT+CEREG?")                           return "+CEREG: 0,1\r\nOK\r\n";
    if (cmd.rfind("AT+CGDCONT", 0) == 0)              return "OK\r\n";
    if (cmd.rfind("AT$MYUSBNETACT=0,1", 0) == 0)          return "OK\r\n$MYURCUSBACT: 0,1,\"10.0.0.2\"\r\n";
    if (cmd.rfind("AT$MYUSBNETACT", 0) == 0)              return "OK\r\n";
    if (cmd == "AT+CSQ")                              return "+CSQ: 21,99\r\nOK\r\n";
    return "ERROR\r\n";
}

static void fakeModem(int fd, std::atomic<bool>& run) {
    std::string buf;
    char c;
    while (run) {
        ssize_t n = ::read(fd, &c, 1);
        if (n <= 0) continue;
        if (c != '\n') { buf += c; continue; }
        if (!buf.empty() && buf.back() == '\r') buf.pop_back();
        if (!buf.empty()) {
            std::string resp = fakeReply(buf);
            ssize_t wr = ::write(fd, resp.data(), resp.size());
            (void)wr;
        }
        buf.clear();
    }
}

int main() {
    std::string slave;
    int master = openPtmxPair(slave);
    if (master < 0) {
        std::cerr << "ptmx pair failed\n";
        return 1;
    }
    std::cout << "fake modem on " << slave << "\n";

    std::atomic<bool> run{true};
    std::thread fm(fakeModem, master, std::ref(run));

    asio::io_context io;
    LteModem::Config cfg;
    cfg.uartDevice = slave;
    cfg.dhcpCommand.clear();                                  // сеть в тесте не трогаем
    cfg.watchdogPeriod = std::chrono::milliseconds{500};
    cfg.regPoll        = std::chrono::milliseconds{200};

    auto modem = std::make_shared<LteModem>(io, cfg);

    std::atomic<bool> online{false};
    modem->onState([&](LteModem::State s, std::string_view info) {
        std::cout << "[state] " << LteModem::stateName(s);
        if (!info.empty()) std::cout << " (" << info << ")";
        std::cout << "\n";
        if (s == LteModem::State::Online) { online = true; io.stop(); }
        if (s == LteModem::State::Error)  io.stop();
    });
    modem->start();

    std::thread t([&] { io.run(); });

    for (int i = 0; i < 100 && !online; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds{100});

    io.stop();
    t.join();

    run = false;
    ::close(master);
    fm.join();

    std::cout << (online ? "TEST PASSED\n" : "TEST FAILED\n");
    return online ? 0 : 1;
}
