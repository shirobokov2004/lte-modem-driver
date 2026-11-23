// lte_demo — пример использования LteModem.
// Запуск на Raspberry Pi:
//   ./lte_demo                 # /dev/serial0, APN "internet"
//   ./lte_demo /dev/ttyAMA0 internet.mts.ru

#include <asio.hpp>

#include <csignal>
#include <iostream>

#include "lte_modem.hpp"

static asio::io_context* g_io = nullptr;

static void onSigint(int) {
    if (g_io) g_io->stop();
}

int main(int argc, char** argv) {
    LteModem::Config cfg;
    if (argc > 1) cfg.uartDevice = argv[1];
    if (argc > 2) cfg.apn        = argv[2];

    asio::io_context io;
    g_io = &io;
    std::signal(SIGINT, onSigint);

    auto modem = std::make_shared<LteModem>(io, cfg);

    modem->onState([](LteModem::State s, std::string_view info) {
        std::cout << "[state] " << LteModem::stateName(s);
        if (!info.empty()) std::cout << " (" << info << ")";
        std::cout << std::endl;
    });
    modem->onSignal([](int rssi) {
        std::cout << "[signal] rssi=" << rssi << std::endl;
    });

    modem->start();

    // Здесь io.run() в главном потоке. При интеграции в большое приложение
    // вынесите в отдельный поток:
    //   std::thread modemThread([&]{ io.run(); });
    io.run();

    // run() вернулся по Ctrl+C: корректно останавливаем модем
    io.restart();
    modem->stop();
    io.run();
    return 0;
}
