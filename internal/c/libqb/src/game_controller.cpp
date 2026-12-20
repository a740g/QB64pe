//----------------------------------------------------------------------------------------------------------------------
// QB64-PE shared device input and GLFW game controller support
//----------------------------------------------------------------------------------------------------------------------

#include "libqb-common.h"

#include "error_handle.h"
#include "event.h"
#include "game_controller.h"
#include "mouse.h"
#include "qbs.h"
#include "rounding.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

    constexpr size_t MaxDeviceEvents = 1024; // Includes the previous and current events.
    constexpr int32_t KeyboardDevice = 1;
    constexpr int32_t MouseDevice = 2;
    constexpr int32_t FirstController = 3;
    constexpr int32_t StrigLimit = 256;
    constexpr int32_t GamepadButtons = GLFW_GAMEPAD_BUTTON_LAST + 1;
    constexpr int32_t GamepadAxes = GLFW_GAMEPAD_AXIS_LAST + 1 + 2; // Include POV axes for the D-pad.
    constexpr auto PollInterval = std::chrono::milliseconds(8);

    struct DeviceState {
        std::vector<double> axes;
        std::vector<double> wheels;
        std::vector<uint8_t> buttons;
        uint64_t sequence = 0;

        DeviceState() = default;

        DeviceState(size_t buttonCount, size_t axisCount, size_t wheelCount) : axes(axisCount), wheels(wheelCount), buttons(buttonCount) {}
    };

    // A growable, bounded ring of complete snapshots. The first two entries are
    // the previous/current states visible to BASIC, followed by pending events.
    // Growth moves the existing buffers; subsequent pushes reuse their storage.
    class DeviceEventQueue {
      public:
        DeviceEventQueue(size_t buttons, size_t axes, size_t wheels) : slots(2, DeviceState(buttons, axes, wheels)) {}

        DeviceState &At(size_t i) {
            return slots[(head + i) % slots.size()];
        }

        const DeviceState &At(size_t i) const {
            return slots[(head + i) % slots.size()];
        }

        DeviceState &Latest() {
            return At(count - 1);
        }

        const DeviceState &Latest() const {
            return At(count - 1);
        }

        size_t Count() const {
            return count;
        }

        void PopFront() {
            head = (head + 1) % slots.size();
            --count;
        }

        DeviceState &Push(uint64_t sequence) {
            if (count == slots.size()) {
                if (count == MaxDeviceEvents) {
                    PopFront();
                } else {
                    std::vector<DeviceState> grown(slots.size() * 2);
                    for (size_t i = 0; i < count; ++i)
                        grown[i] = std::move(At(i));
                    slots.swap(grown);
                    head = 0;
                }
            }

            auto &event = At(count);
            event = Latest();
            event.sequence = sequence;
            ++count;
            return event;
        }

      private:
        std::vector<DeviceState> slots;
        size_t head = 0;
        size_t count = 2;
    };

    struct Device {
        std::string name;
        std::string guid;
        std::string description;
        bool mapped = false;
        bool connected = true;
        int jid = -1;
        DeviceEventQueue events;
        std::bitset<StrigLimit> pressed;

        Device(std::string name, size_t buttons, size_t axes = 0, size_t wheels = 0) : name(std::move(name)), events(buttons, axes, wheels) {}
    };

    struct StrigEvent {
        uint32_t id = 0;
        int64_t pass = 0;
        int32_t option = 0; // 0 = OFF, 1 = ON, 2 = STOP
        uint32_t pending = 0;
    };

    std::mutex deviceMutex;
    std::vector<Device> devices; // Slot zero is unused.
    int32_t selectedDevice = -1;
    uint64_t eventSequence = 1;
    std::array<StrigEvent, StrigLimit * StrigLimit> strigEvents;
    bool strigInProgress = false;

    // GLFW returns snapshots. Copy its raw arrays before another GLFW query can
    // discover a disconnection and invalidate them. Mapped gamepad state is owned
    // by the caller already.
    struct ControllerSample {
        bool mapped = false;
        GLFWgamepadstate gamepad{};
        std::vector<float> axes;
        std::vector<unsigned char> buttons;
        std::vector<unsigned char> hats;

        size_t AxisCount() const {
            return mapped ? GamepadAxes : axes.size() + hats.size() * 2;
        }

        size_t ButtonCount() const {
            return mapped ? GamepadButtons : buttons.size();
        }
    };

    // Controller bindings and connection generations are accessed exclusively by
    // the GLFW owner thread.
    struct ControllerBinding {
        int32_t device = 0;
        bool mapped = false;
        size_t axisCount = 0;
        size_t buttonCount = 0;
    };

    std::array<ControllerBinding, GLFW_JOYSTICK_LAST + 1> bindings;
    std::array<uint64_t, GLFW_JOYSTICK_LAST + 1> generations{};
    bool controllersEnabled = false;
    bool controllersRunning = false;
    bool callbackInstalled = false;
    bool rawControllers = false;
    bool pollRequested = false;
    std::chrono::steady_clock::time_point nextPoll;

    Device *FindDevice(int32_t index) {
        if (index < 1 || static_cast<size_t>(index) >= devices.size())
            return nullptr;
        return &devices[index];
    }

    void RecordPress(Device &device, int32_t deviceNumber, size_t button) {
        if (button >= StrigLimit)
            return;

        device.pressed.set(button);
        const int32_t controller = deviceNumber - FirstController;
        if (controller >= StrigLimit)
            return;

        auto &event = strigEvents[controller * StrigLimit + button];
        if (!event.id || !event.option)
            return;

        if (event.option == 2)
            event.pending = 1;
        else if (event.pending < std::numeric_limits<uint32_t>::max())
            ++event.pending;
        qbevent = 1;
    }

    void UpdateAxis(Device &device, size_t axis, double value) {
        if (device.events.Latest().axes[axis] != value)
            device.events.Push(eventSequence++).axes[axis] = value;
    }

    void UpdateButton(Device &device, int32_t deviceNumber, size_t button, bool down, bool recordPress) {
        if (device.events.Latest().buttons[button] == down)
            return;

        device.events.Push(eventSequence++).buttons[button] = down;
        if (down && recordPress)
            RecordPress(device, deviceNumber, button);
    }

    double NormalizeAxis(float value) {
        return std::isfinite(value) ? std::clamp(static_cast<double>(value), -1.0, 1.0) : 0.0;
    }

    double ReadControllerAxis(const ControllerSample &sample, size_t axis) {
        if (sample.mapped) {
            const auto &mapped = sample.gamepad;
            if (axis <= GLFW_GAMEPAD_AXIS_LAST)
                return NormalizeAxis(mapped.axes[axis]);

            // The standard D-pad is also available as the last pair of axes, in
            // the same orientation as the existing QB64 POV convention.
            if (axis == GLFW_GAMEPAD_AXIS_LAST + 1)
                return (mapped.buttons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT] == GLFW_PRESS) - (mapped.buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT] == GLFW_PRESS);
            return (mapped.buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN] == GLFW_PRESS) - (mapped.buttons[GLFW_GAMEPAD_BUTTON_DPAD_UP] == GLFW_PRESS);
        }

        if (axis < sample.axes.size())
            return NormalizeAxis(sample.axes[axis]);

        // The public joystick API provides hats separately from ordinary axes.
        const auto hatAxis = axis - sample.axes.size();
        const auto hat = sample.hats[hatAxis / 2];
        if (hatAxis % 2 == 0)
            return bool(hat & GLFW_HAT_RIGHT) - bool(hat & GLFW_HAT_LEFT);
        return bool(hat & GLFW_HAT_DOWN) - bool(hat & GLFW_HAT_UP);
    }

    bool ReadControllerButton(const ControllerSample &sample, size_t button) {
        return (sample.mapped ? sample.gamepad.buttons[button] : sample.buttons[button]) == GLFW_PRESS;
    }

    void ApplyControllerState(Device &device, int32_t deviceNumber, const ControllerSample &sample, bool initial, bool recordPress) {
        if (initial) {
            auto &state = device.events.Latest();
            for (size_t i = 0; i < sample.AxisCount(); ++i)
                state.axes[i] = ReadControllerAxis(sample, i);
            for (size_t i = 0; i < sample.ButtonCount(); ++i)
                state.buttons[i] = ReadControllerButton(sample, i);
            device.events.At(0) = state;
            return;
        }

        for (size_t i = 0; i < sample.AxisCount(); ++i)
            UpdateAxis(device, i, ReadControllerAxis(sample, i));
        for (size_t i = 0; i < sample.ButtonCount(); ++i)
            UpdateButton(device, deviceNumber, i, ReadControllerButton(sample, i), recordPress);
    }

    void PublishControllerState(const ControllerBinding &binding, const ControllerSample &sample) {
        if (!binding.device)
            return;

        std::lock_guard lock(deviceMutex);
        auto &device = devices[binding.device];
        if (device.connected)
            ApplyControllerState(device, binding.device, sample, false, true);
    }

    void DisconnectDevice(Device &device, int32_t deviceNumber) {
        if (!device.connected)
            return;

        for (size_t i = 0; i < device.events.Latest().buttons.size(); ++i)
            UpdateButton(device, deviceNumber, i, false, false);
        for (size_t i = 0; i < device.events.Latest().axes.size(); ++i)
            UpdateAxis(device, i, 0.0);

        device.connected = false;
        device.jid = -1;
    }

    void DisconnectJoystick(int jid) {
        auto &binding = bindings[jid];
        if (binding.device) {
            std::lock_guard lock(deviceMutex);
            DisconnectDevice(devices[binding.device], binding.device);
        }
        binding = {};
    }

    void JoystickConnectionCallback(int jid, int event) {
        if (!controllersRunning)
            return;

        ++generations[jid];
        if (event == GLFW_DISCONNECTED || (event == GLFW_CONNECTED && bindings[jid].device))
            DisconnectJoystick(jid);
        pollRequested = true;
    }

    template <typename T> bool CopyControls(std::vector<T> &destination, const T *source, int count) {
        if (count < 0 || (count > 0 && !source))
            return false;
        if (count)
            destination.assign(source, source + count);
        else
            destination.clear();
        return true;
    }

    bool ReadControllerSample(int jid, bool mapped, ControllerSample &sample) {
        const auto generation = generations[jid];
        sample.mapped = mapped;
        if (mapped)
            return glfwGetGamepadState(jid, &sample.gamepad) == GLFW_TRUE && generations[jid] == generation;

        int count = 0;
        const auto *axes = glfwGetJoystickAxes(jid, &count);
        if (generations[jid] != generation || !CopyControls(sample.axes, axes, count))
            return false;

        const auto *buttons = glfwGetJoystickButtons(jid, &count);
        if (generations[jid] != generation || !CopyControls(sample.buttons, buttons, count))
            return false;

        const auto *hats = glfwGetJoystickHats(jid, &count);
        if (generations[jid] != generation || !CopyControls(sample.hats, hats, count))
            return false;

        // A valid joystick may have zero controls of a particular type, for which
        // GLFW can return NULL. Confirm presence before publishing the snapshot.
        return glfwJoystickPresent(jid) == GLFW_TRUE && generations[jid] == generation;
    }

    int32_t FindPreviousController(const ControllerSample &sample, const std::string &name, const std::string &guid) {
        int32_t match = 0;
        for (size_t i = FirstController; i < devices.size(); ++i) {
            const auto &device = devices[i];
            if (device.jid >= 0 || device.mapped != sample.mapped || device.events.Latest().axes.size() != sample.AxisCount() ||
                device.events.Latest().buttons.size() != sample.ButtonCount())
                continue;
            if (guid.empty() ? (device.guid.empty() && device.description == name) : device.guid == guid) {
                if (device.description == name)
                    return static_cast<int32_t>(i);
                if (!match)
                    match = static_cast<int32_t>(i);
            }
        }
        return match;
    }

    void AttachJoystick(int jid, ControllerSample &sample) {
        const auto generation = generations[jid];
        const char *name = glfwGetJoystickName(jid);
        if (!name)
            return;
        const std::string description(name);
        const char *guid = glfwGetJoystickGUID(jid);
        if (!guid)
            return;
        const std::string identity(guid);

        const bool mapped = !rawControllers && glfwJoystickIsGamepad(jid);
        if (generations[jid] != generation || !ReadControllerSample(jid, mapped, sample) || generations[jid] != generation)
            return;

        std::lock_guard lock(deviceMutex);
        int32_t deviceNumber = FindPreviousController(sample, description, identity);
        const bool initial = !deviceNumber;
        if (initial) {
            std::string descriptor = "[CONTROLLER][[NAME][" + description + "]]";
            if (sample.ButtonCount())
                descriptor += "[BUTTON]";
            if (sample.AxisCount())
                descriptor += "[AXIS]";
            if (sample.mapped)
                descriptor += "[GAMEPAD]";

            deviceNumber = static_cast<int32_t>(devices.size());
            auto &device = devices.emplace_back(std::move(descriptor), sample.ButtonCount(), sample.AxisCount());
            device.guid = identity;
            device.description = description;
            device.mapped = sample.mapped;
        }

        auto &device = devices[deviceNumber];
        device.connected = true;
        device.jid = jid;
        ApplyControllerState(device, deviceNumber, sample, initial, false);
        bindings[jid] = {deviceNumber, sample.mapped, sample.AxisCount(), sample.ButtonCount()};
    }

    template <typename T> T ReadSelected(int32_t i, int32_t passed, std::vector<T> DeviceState::*control) {
        std::unique_lock lock(deviceMutex);
        if (!passed)
            i = 1;

        auto *device = FindDevice(selectedDevice);
        if (!device || i < 1 || static_cast<size_t>(i) > (device->events.At(1).*control).size()) {
            lock.unlock();
            error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
            return 0;
        }
        return (device->events.At(1).*control)[i - 1];
    }

    template <typename T> int32_t ReadCount(int32_t i, int32_t passed, std::vector<T> DeviceState::*control) {
        std::unique_lock lock(deviceMutex);
        auto *device = FindDevice(passed ? i : selectedDevice);
        if (!device) {
            lock.unlock();
            error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
            return 0;
        }
        return static_cast<int32_t>((device->events.Latest().*control).size());
    }

    struct StrigTarget {
        int32_t controller;
        int32_t button;
        bool current;
    };

    bool ParseStrigTarget(int32_t i, int32_t controller, bool controllerPassed, StrigTarget &target) {
        if (i < 0 || i > 65535 || (controllerPassed && (controller < 1 || controller > 65535))) {
            error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
            return false;
        }

        target.controller = controllerPassed ? controller - 1 : (i & 2) >> 1;
        target.button = i >> 2;
        target.current = (i & 1) != 0;
        return true;
    }

    StrigEvent *FindPendingStrigEvent() {
        if (strigInProgress || devices.size() < FirstController)
            return nullptr;

        const size_t count = std::min(devices.size() - FirstController, static_cast<size_t>(StrigLimit)) * StrigLimit;
        for (size_t i = 0; i < count; ++i) {
            auto &event = strigEvents[i];
            if (event.id && event.option == 1 && event.pending)
                return &event;
        }
        return nullptr;
    }

} // namespace

void DeviceInput_Initialize(bool enableControllers) {
    std::lock_guard lock(deviceMutex);
    controllersEnabled = enableControllers;
    const char *raw = std::getenv("QB64PE_GAMEPAD_RAW");
    rawControllers = raw && std::string_view(raw) == "1";

    devices.clear();
    devices.emplace_back("", 0);
    devices.emplace_back("[KEYBOARD][BUTTON]", 512);
    devices.emplace_back("[MOUSE][BUTTON][AXIS][WHEEL]", Mouse_MaxSupportedButtons, 2, 4);
    selectedDevice = -1;
    eventSequence = 1;
    strigEvents.fill({});
    strigInProgress = false;
}

bool GameController_Enabled() {
    return controllersEnabled;
}

bool GameController_Running() {
    return controllersRunning;
}

void GameController_Start() {
    if (!controllersEnabled || controllersRunning)
        return;

    controllersRunning = true;
    callbackInstalled = false;
    pollRequested = true;
    GameController_Poll();

    // Reconcile previously registered devices when the backend is restarted.
    std::lock_guard lock(deviceMutex);
    for (size_t i = FirstController; i < devices.size(); ++i) {
        if (devices[i].jid < 0)
            DisconnectDevice(devices[i], static_cast<int32_t>(i));
    }
}

void GameController_Poll() {
    if (!controllersRunning)
        return;

    const auto now = std::chrono::steady_clock::now();
    if (!pollRequested && now < nextPoll)
        return;
    pollRequested = false;
    nextPoll = now + PollInterval;

    // Installing the public connection callback initializes GLFW's joystick
    // subsystem. Retry transient initialization failures at a bounded rate.
    if (!callbackInstalled) {
        glfwGetError(nullptr);
        glfwSetJoystickCallback(JoystickConnectionCallback);
        if (glfwGetError(nullptr) != GLFW_NO_ERROR) {
            nextPoll = now + std::chrono::seconds(1);
            return;
        }
        callbackInstalled = true;
    }

    // Reuse owned raw sample storage across devices and polls. A mapped
    // controller needs only the fixed-size GLFWgamepadstate.
    static ControllerSample sample;
    for (int jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; ++jid) {
        auto &binding = bindings[jid];
        if (!binding.device) {
            if (glfwJoystickPresent(jid))
                AttachJoystick(jid, sample);
        } else {
            const bool available = ReadControllerSample(jid, binding.mapped, sample);
            if (available && binding.device && binding.axisCount == sample.AxisCount() && binding.buttonCount == sample.ButtonCount()) {
                PublishControllerState(binding, sample);
            } else {
                DisconnectJoystick(jid);
            }
        }
    }
}

void GameController_Stop() {
    if (!controllersRunning)
        return;

    controllersRunning = false;
    glfwSetJoystickCallback(nullptr);
    callbackInstalled = false;
    for (auto &binding : bindings)
        binding = {};

    // Retain logical device records if the GLFW backend is restarted.
    std::lock_guard lock(deviceMutex);
    for (size_t i = FirstController; i < devices.size(); ++i)
        devices[i].jid = -1;
}

void DeviceInput_KeyboardButton(uint32_t button, bool down) {
    std::lock_guard lock(deviceMutex);
    auto *device = FindDevice(KeyboardDevice);
    if (device && button < device->events.Latest().buttons.size())
        UpdateButton(*device, KeyboardDevice, button, down, false);
}

void DeviceInput_MouseButton(int32_t button, bool down) {
    std::lock_guard lock(deviceMutex);
    auto *device = FindDevice(MouseDevice);
    if (device && button >= 0 && static_cast<size_t>(button) < device->events.Latest().buttons.size())
        device->events.Push(eventSequence++).buttons[button] = down;
}

void DeviceInput_MousePosition(double x, double y) {
    std::lock_guard lock(deviceMutex);
    if (auto *device = FindDevice(MouseDevice)) {
        auto &event = device->events.Push(eventSequence++);
        event.axes[0] = x;
        event.axes[1] = y;
    }
}

void DeviceInput_MouseMotion(double x, double y) {
    std::lock_guard lock(deviceMutex);
    if (auto *device = FindDevice(MouseDevice)) {
        auto &event = device->events.Push(eventSequence++);
        event.wheels[0] = x;
        event.wheels[1] = y;
        auto &reset = device->events.Push(eventSequence++);
        reset.wheels[0] = reset.wheels[1] = 0.0;
    }
}

void DeviceInput_MouseScroll(double x, double y) {
    std::lock_guard lock(deviceMutex);
    if (auto *device = FindDevice(MouseDevice)) {
        auto &event = device->events.Push(eventSequence++);
        event.wheels[2] = y;
        event.wheels[3] = x;
        auto &reset = device->events.Push(eventSequence++);
        reset.wheels[2] = reset.wheels[3] = 0.0;
    }
}

int32_t func__devices() {
    std::lock_guard lock(deviceMutex);
    return devices.empty() ? 0 : static_cast<int32_t>(devices.size() - 1);
}

qbs *func__device(int32_t i, int32_t passed) {
    std::unique_lock lock(deviceMutex);
    const auto *device = FindDevice(passed ? i : selectedDevice);
    if (!device) {
        lock.unlock();
        error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
        return qbs_new(0, 1);
    }

    auto name = device->name;
    if (!device->connected)
        name += "[DISCONNECTED]";
    lock.unlock();
    auto *result = qbs_new(static_cast<int32_t>(name.size()), 1);
    if (!name.empty())
        std::memcpy(result->chr, name.data(), name.size());
    return result;
}

int32_t func__deviceinput(int32_t i, int32_t passed) {
    std::unique_lock lock(deviceMutex);
    selectedDevice = -1;
    if (!passed) {
        uint64_t oldest = std::numeric_limits<uint64_t>::max();
        i = 0;
        for (size_t j = 1; j < devices.size(); ++j) {
            const auto &events = devices[j].events;
            if (events.Count() > 2 && events.At(2).sequence < oldest) {
                oldest = events.At(2).sequence;
                i = static_cast<int32_t>(j);
            }
        }
        if (!i)
            return 0;
    }

    auto *device = FindDevice(i);
    if (!device) {
        lock.unlock();
        error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
        return 0;
    }

    selectedDevice = i;
    if (device->events.Count() <= 2)
        return 0;
    device->events.PopFront();
    return passed ? -1 : i;
}

int32_t func__button(int32_t i, int32_t passed) {
    return ReadSelected(i, passed, &DeviceState::buttons) ? -1 : 0;
}

int32_t func__buttonchange(int32_t i, int32_t passed) {
    std::unique_lock lock(deviceMutex);
    if (!passed)
        i = 1;
    auto *device = FindDevice(selectedDevice);
    if (!device || i < 1 || static_cast<size_t>(i) > device->events.At(1).buttons.size()) {
        lock.unlock();
        error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
        return 0;
    }
    return device->events.At(0).buttons[i - 1] - device->events.At(1).buttons[i - 1];
}

double func__axis(int32_t i, int32_t passed) {
    return ReadSelected(i, passed, &DeviceState::axes);
}

double func__wheel(int32_t i, int32_t passed) {
    return ReadSelected(i, passed, &DeviceState::wheels);
}

int32_t func__lastbutton(int32_t i, int32_t passed) {
    return ReadCount(i, passed, &DeviceState::buttons);
}

int32_t func__lastaxis(int32_t i, int32_t passed) {
    return ReadCount(i, passed, &DeviceState::axes);
}

int32_t func__lastwheel(int32_t i, int32_t passed) {
    return ReadCount(i, passed, &DeviceState::wheels);
}

int32_t func_stick(int32_t i, int32_t axisGroup, int32_t passed) {
    if (!controllersEnabled)
        return 128;
    if (!passed)
        axisGroup = 1;
    if (i < 0 || i > 65535 || axisGroup < 1 || axisGroup > 65535) {
        error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
        return 0;
    }

    const size_t axis = (i & 1) + (axisGroup - 1) * 2;
    std::lock_guard lock(deviceMutex);
    const auto *device = FindDevice(FirstController + (i >> 1));
    if (!device || !device->connected || axis >= device->events.Latest().axes.size())
        return 128;

    double value = device->events.Latest().axes[axis];
    if (value > -0.01 && value <= 0.01)
        value = 0.0;
    return std::clamp(qbr_double_to_long(value * 127.0) + 127, 1, 254);
}

int32_t func_strig(int32_t i, int32_t controller, int32_t passed) {
    if (!controllersEnabled)
        return 0;
    StrigTarget target;
    if (!ParseStrigTarget(i, controller, passed != 0, target))
        return 0;

    std::lock_guard lock(deviceMutex);
    auto *device = FindDevice(FirstController + target.controller);
    if (!device || static_cast<size_t>(target.button) >= device->events.Latest().buttons.size())
        return 0;

    if (target.current)
        return device->connected && device->events.Latest().buttons[target.button] ? -1 : 0;

    if (target.button < StrigLimit && device->pressed.test(target.button)) {
        device->pressed.reset(target.button);
        return -1;
    }
    return 0;
}

void onstrig_setup(int32_t i, int32_t controller, int32_t controllerPassed, uint32_t id, int64_t pass) {
    if (!controllersEnabled || is_error_pending())
        return;
    StrigTarget target;
    if (!ParseStrigTarget(i, controller, controllerPassed != 0, target))
        return;
    if (target.current) {
        error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
        return;
    }
    if (target.controller >= StrigLimit || target.button >= StrigLimit)
        return;

    std::lock_guard lock(deviceMutex);
    auto &event = strigEvents[target.controller * StrigLimit + target.button];
    event.pending = 0;
    event.pass = pass;
    event.id = id;
}

void sub_strig(int32_t i, int32_t controller, int32_t option, int32_t passed) {
    if (!controllersEnabled || is_error_pending())
        return;

    size_t first = 0, last = strigEvents.size();
    if (passed) {
        StrigTarget target;
        if (!ParseStrigTarget(i, controller, (passed & 2) != 0, target))
            return;
        if (target.current) {
            error(QB_ERROR_ILLEGAL_FUNCTION_CALL);
            return;
        }
        if (target.controller >= StrigLimit || target.button >= StrigLimit)
            return;
        first = target.controller * StrigLimit + target.button;
        last = first + 1;
    }

    std::lock_guard lock(deviceMutex);
    for (size_t j = first; j < last; ++j) {
        auto &event = strigEvents[j];
        switch (option) {
        case 1: // ON
            event.option = 1;
            if (event.pending)
                qbevent = 1;
            break;
        case 2: // OFF
            event.option = 0;
            event.pending = 0;
            break;
        case 3: // STOP
            event.option = 2;
            if (event.pending)
                event.pending = 1;
            break;
        }
    }
}

bool DeviceInput_TakeStrigEvent(uint32_t &id, int64_t &pass) {
    std::lock_guard lock(deviceMutex);
    if (auto *event = FindPendingStrigEvent()) {
        --event->pending;
        strigInProgress = true;
        id = event->id;
        pass = event->pass;
        return true;
    }
    return false;
}

void DeviceInput_FinishStrigEvent() {
    std::lock_guard lock(deviceMutex);
    strigInProgress = false;
}

void DeviceInput_NotifyPendingStrigEvents() {
    std::lock_guard lock(deviceMutex);
    if (FindPendingStrigEvent())
        qbevent = 1;
}
