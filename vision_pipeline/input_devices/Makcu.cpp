#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <thread>

#include "Makcu.h"

namespace
{
std::string uppercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    return value;
}

bool isAutomaticPort(const std::string& port)
{
    const std::string normalized = uppercase(port);
    return normalized.empty() || normalized == "COM0" ||
        normalized == "AUTO";
}

MakcuConnection::FirmwareMode firmwareModeFromConfig(
    const std::string& port, unsigned int baudRate, const std::string& firmware)
{
    std::cout << "[Makcu] Config: port=\"" << port << "\", baudrate=" << baudRate
              << ", firmware=\"" << firmware << "\"" << std::endl;
    return uppercase(firmware) == "MEDIUS"
        ? MakcuConnection::FirmwareMode::Medius
        : MakcuConnection::FirmwareMode::Standard;
}

makcu::MouseButton buttonEnum(int button)
{
    switch (button)
    {
    case 0: return makcu::MouseButton::LEFT;
    case 1: return makcu::MouseButton::RIGHT;
    case 2: return makcu::MouseButton::MIDDLE;
    case 3: return makcu::MouseButton::SIDE1;
    case 4: return makcu::MouseButton::SIDE2;
    default: return makcu::MouseButton::LEFT;
    }
}
}

MakcuConnection::MakcuConnection(const std::string& port, unsigned int baud_rate,
    FirmwareMode mode, bool verboseLogging)
    : left_active(false)
    , right_active(false)
    , middle_active(false)
    , side1_active(false)
    , side2_active(false)
    , trackinging_active(false)
    , Triggering_active(false)
    , zooming_active(false)
    , is_open_(false)
    , has_sent_move_(false)
    , last_move_succeeded_(false)
    , firmware_mode_(mode)
    , verbose_logging_(verboseLogging)
    , mediusDev(nullptr)
{
    std::string selectedPort = isAutomaticPort(port) ? "" : port;

    serial_port_ = selectedPort;

    if (firmware_mode_ == FirmwareMode::Medius)
    {
        const uint32_t abiVersion = medius_abi_version();
        if (abiVersion != MEDIUS_ABI_VERSION)
        {
            std::cerr << "[Makcu] Medius ABI mismatch: expected " << MEDIUS_ABI_VERSION
                      << ", library reports " << abiVersion << "." << std::endl;
            return;
        }
        std::cout << "[Makcu] Medius: opening port and performing handshake (configured baudrate "
                  << baud_rate << " is managed by the Medius library)." << std::endl;
        MediusStatus status;
        if (selectedPort.empty())
        {
            status = medius_device_find_mouse_box(&mediusDev);
        }
        else
        {
            std::string formattedPort = selectedPort;
            if (selectedPort.find("\\\\.\\") == std::string::npos) {
                formattedPort = "\\\\.\\" + selectedPort;
            }
            status = medius_device_open(formattedPort.c_str(), &mediusDev);
        }

        is_open_ = (status == MEDIUS_STATUS_OK && mediusDev != nullptr);
        if (!is_open_)
        {
            char errorMessage[2048]{};
            if (status != MEDIUS_STATUS_OK)
                medius_last_error_message(errorMessage, sizeof(errorMessage));
            std::cerr << "[Makcu] Failed to connect to Medius device on port " 
                      << (selectedPort.empty() ? "auto" : selectedPort) << ": Error " << status;
            if (status == MEDIUS_STATUS_ERR_NO_REPLY)
                std::cerr << " (no handshake reply)";
            else if (status == MEDIUS_STATUS_ERR_BAD_PROTO_VER)
                std::cerr << " (unsupported control protocol version "
                          << static_cast<unsigned int>(medius_last_error_proto_ver()) << ")";
            if (errorMessage[0] != '\0')
                std::cerr << " (" << errorMessage << ")";
            else if (status == MEDIUS_STATUS_OK)
                std::cerr << " (library returned no device handle)";
            else
                std::cerr << " (no error detail from Medius library)";
            std::cerr << std::endl;
            return;
        }

        std::cout << "[Makcu] Connected via Medius device: " << (selectedPort.empty() ? "auto" : selectedPort) << std::endl;
        return;
    }

    device_ = std::make_unique<makcu::Device>();
    if (selectedPort.rfind("\\\\.\\", 0) == 0)
        selectedPort.erase(0, 4);

    std::cout << "[Makcu] Standard: connecting to "
              << (selectedPort.empty() ? "auto" : selectedPort)
              << " (port open, initial baud switch and device validation)." << std::endl;
    if (!device_->connect(selectedPort))
    {
        std::cerr << "[Makcu] Unable to connect to MAKCU device: the Standard library "
                     "did not report which connection step failed (port discovery/open, "
                     "initial baud switch, device validation or monitoring)." << std::endl;
        return;
    }

    uint32_t actualBaud = baud_rate > 0 ? baud_rate : 4000000;
    if (actualBaud != 4000000)
    {
        std::cout << "[Makcu] Standard: setting and validating requested baudrate "
                  << actualBaud << "." << std::endl;
        if (!device_->setBaudRate(actualBaud))
        {
            std::cerr << "[Makcu] Standard: baudrate change or communication validation failed; "
                         "the library does not expose further details." << std::endl;
            device_->disconnect();
            return;
        }
    }

    device_->setMouseButtonCallback([this](makcu::MouseButton btn, bool pressed) {
        setButtonState(static_cast<uint8_t>(btn), pressed);
    });

    device_->enableButtonMonitoring(true);

    is_open_ = true;

    auto info = device_->getDeviceInfo();
    if (!info.port.empty())
    {
        serial_port_ = info.port;
    }

    std::cout << "[Makcu] Connected via makcu::Device: " << serial_port_
              << " (requested baudrate " << actualBaud << ")" << std::endl;
}

MakcuConnection::MakcuConnection(const std::string& port, unsigned int baud_rate, bool isMedius)
    : MakcuConnection(port, baud_rate, isMedius ? FirmwareMode::Medius : FirmwareMode::Standard)
{
}

MakcuConnection::MakcuConnection(const std::string& port, unsigned int baud_rate,
    const std::string& firmwareStr, bool verboseLogging)
    : MakcuConnection(port, baud_rate, firmwareModeFromConfig(port, baud_rate, firmwareStr),
        verboseLogging)
{
}

MakcuConnection::~MakcuConnection()
{
    is_open_ = false;
    if (mediusDev)
    {
        medius_device_free(mediusDev);
        mediusDev = nullptr;
    }
    if (device_)
    {
        device_->disconnect();
        device_.reset();
    }
}

bool MakcuConnection::isOpen() const
{
    if (firmware_mode_ == FirmwareMode::Medius)
    {
        return is_open_ && (mediusDev != nullptr);
    }
    return is_open_ && device_ && device_->isConnected();
}

bool MakcuConnection::sendCommand(const std::string& command)
{
    if (firmware_mode_ == FirmwareMode::Medius)
        return false;

    std::lock_guard<std::mutex> lock(write_mutex_);
    return sendCommandLocked(command);
}

bool MakcuConnection::sendCommandLocked(const std::string& command)
{
    if (firmware_mode_ == FirmwareMode::Medius)
        return false;

    if (!is_open_ || !device_ || command.empty())
        return false;

    return device_->sendRawCommand(command);
}

void MakcuConnection::move(int x, int y)
{
    if (!is_open_ || (x == 0 && y == 0))
        return;

    x = std::clamp(x, static_cast<int>(std::numeric_limits<int16_t>::min()),
        static_cast<int>(std::numeric_limits<int16_t>::max()));
    y = std::clamp(y, static_cast<int>(std::numeric_limits<int16_t>::min()),
        static_cast<int>(std::numeric_limits<int16_t>::max()));

    if (firmware_mode_ == FirmwareMode::Medius)
    {
        if (!mediusDev)
            return;
        const MediusStatus status = medius_device_move_rel(mediusDev, static_cast<int16_t>(x), static_cast<int16_t>(y));
        const bool sent = (status == MEDIUS_STATUS_OK);
        has_sent_move_ = true;
        last_move_succeeded_ = sent;
        if (!sent)
            return;

        static std::mutex logMutex;
        static std::chrono::steady_clock::time_point lastMoveLog{};
        static bool hasLoggedMove = false;
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(logMutex);
        if (!hasLoggedMove || now - lastMoveLog >= std::chrono::seconds(1))
        {
            if (verbose_logging_)
                std::cout << "[Makcu] Sent move command via Medius: move(" << x << "," << y << ")" << std::endl;
            lastMoveLog = now;
            hasLoggedMove = true;
        }
        return;
    }

    if (!device_)
        return;

    const bool sent = device_->mouseMove(static_cast<int32_t>(x), static_cast<int32_t>(y));
    has_sent_move_ = true;
    last_move_succeeded_ = sent;
    if (!sent)
        return;

    static std::mutex logMutex;
    static std::chrono::steady_clock::time_point lastMoveLog{};
    static bool hasLoggedMove = false;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(logMutex);
    if (!hasLoggedMove || now - lastMoveLog >= std::chrono::seconds(1))
    {
        if (verbose_logging_)
            std::cout << "[Makcu] Sent move command via makcu::Device to " << serial_port_
                      << ": move(" << x << "," << y << ")" << std::endl;
        lastMoveLog = now;
        hasLoggedMove = true;
    }
}

void MakcuConnection::click(int button)
{
    if (!is_open_)
        return;

    if (firmware_mode_ == FirmwareMode::Medius)
    {
        if (!mediusDev)
            return;
        std::lock_guard<std::mutex> lock(write_mutex_);
        MediusUsage usage = medius_usage_button(static_cast<uint8_t>(button));
        medius_device_press(mediusDev, usage);
        medius_device_soft_release(mediusDev, usage);
        return;
    }

    if (!device_)
        return;

    std::lock_guard<std::mutex> lock(write_mutex_);
    device_->click(buttonEnum(button));
}

void MakcuConnection::press(int button)
{
    if (!is_open_)
        return;

    if (firmware_mode_ == FirmwareMode::Medius)
    {
        if (!mediusDev)
            return;
        MediusUsage usage = medius_usage_button(static_cast<uint8_t>(button));
        medius_device_press(mediusDev, usage);
        return;
    }

    if (!device_)
        return;

    device_->mouseDown(buttonEnum(button));
}

void MakcuConnection::release(int button)
{
    if (!is_open_)
        return;

    if (firmware_mode_ == FirmwareMode::Medius)
    {
        if (!mediusDev)
            return;
        MediusUsage usage = medius_usage_button(static_cast<uint8_t>(button));
        medius_device_soft_release(mediusDev, usage);
        return;
    }

    if (!device_)
        return;

    device_->mouseUp(buttonEnum(button));
}

void MakcuConnection::testMove()
{
    if (!is_open_)
        return;

    move(50, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    move(-50, 0);
    std::cout << "[Makcu] Test move command executed" << std::endl;
}

void MakcuConnection::setButtonState(uint8_t button, bool pressed)
{
    switch (button)
    {
    case 0:
        left_active = pressed;
        Triggering_active = pressed;
        break;
    case 1:
        right_active = pressed;
        trackinging_active = pressed;
        zooming_active = pressed;
        break;
    case 2:
        middle_active = pressed;
        break;
    case 3:
        side1_active = pressed;
        break;
    case 4:
        side2_active = pressed;
        break;
    }
}
