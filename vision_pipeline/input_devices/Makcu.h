#ifndef MAKCU_CONNECTION_H
#define MAKCU_CONNECTION_H

#include <string>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <memory>
#include "../modules/makcu/include/makcu.h"

#if defined(interface)
#pragma push_macro("interface")
#undef interface
#define MAKCU_RESTORES_INTERFACE_MACRO
#endif
#include "../modules/medius-capi/medius-capi-x86_64-pc-windows-msvc/include/medius.h"
#if defined(MAKCU_RESTORES_INTERFACE_MACRO)
#pragma pop_macro("interface")
#undef MAKCU_RESTORES_INTERFACE_MACRO
#endif

class MakcuConnection
{
public:
    enum class FirmwareMode
    {
        Standard,
        Medius
    };

    MakcuConnection(const std::string& port, unsigned int baud_rate,
        FirmwareMode mode = FirmwareMode::Standard, bool verboseLogging = false);
    MakcuConnection(const std::string& port, unsigned int baud_rate, bool isMedius);
    MakcuConnection(const std::string& port, unsigned int baud_rate,
        const std::string& firmwareStr, bool verboseLogging = false);
    ~MakcuConnection();

    bool isOpen() const;

    void click(int button);
    void press(int button);
    void release(int button);
    void move(int x, int y);
    bool hasSentMove() const { return has_sent_move_.load(); }
    bool lastMoveSucceeded() const { return last_move_succeeded_.load(); }

    void testMove();
    FirmwareMode getFirmwareMode() const { return firmware_mode_; }

    // Physical button states reported by the device (written by the serial input thread).
    // Which button means what is decided by the configured hotkeys in the adapter.
    std::atomic<bool> left_active;
    std::atomic<bool> right_active;
    std::atomic<bool> middle_active;
    std::atomic<bool> side1_active;
    std::atomic<bool> side2_active;
    std::atomic<bool> trackinging_active;
    std::atomic<bool> Triggering_active;
    std::atomic<bool> zooming_active;

private:
    bool sendCommand(const std::string& command);
    bool sendCommandLocked(const std::string& command);
    void setButtonState(uint8_t button, bool pressed);
    void clearButtonStates();

private:
    std::unique_ptr<makcu::Device> device_;
    struct MediusDevice* mediusDev = nullptr;
    std::string serial_port_;
    unsigned int baud_rate_;
    FirmwareMode firmware_mode_;
    bool verbose_logging_{ false };
    std::atomic<bool> is_open_;
    std::atomic<bool> has_sent_move_{false};
    std::atomic<bool> last_move_succeeded_{false};
    std::mutex write_mutex_;
};

#endif // MAKCU_CONNECTION_H
