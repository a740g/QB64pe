//----------------------------------------------------------------------------------------------------------------------
// QB64-PE shared device input and GLFW game controller support
//----------------------------------------------------------------------------------------------------------------------

#pragma once

#include <cstdint>

struct qbs;

// Called before starting the BASIC program thread. Keyboard and mouse slots
// are always present, including in console-only programs.
void DeviceInput_Initialize(bool enableControllers);

// GLFW lifecycle and polling, exclusively on the process's initial thread.
bool GameController_Enabled();
bool GameController_Running();
void GameController_Start();
void GameController_Poll();
void GameController_Stop();

// Producers of the shared keyboard and mouse event streams. Each operation
// publishes complete snapshots while holding the registry lock.
void DeviceInput_KeyboardButton(uint32_t button, bool down);
void DeviceInput_MouseButton(int32_t button, bool down);
void DeviceInput_MousePosition(double x, double y);
void DeviceInput_MouseMotion(double x, double y);
void DeviceInput_MouseScroll(double x, double y);

// BASIC device input functions, also used by generated C++ programs.
int32_t func__devices();
qbs *func__device(int32_t i, int32_t passed);
int32_t func__deviceinput(int32_t i, int32_t passed);
int32_t func__button(int32_t i, int32_t passed);
int32_t func__buttonchange(int32_t i, int32_t passed);
double func__axis(int32_t i, int32_t passed);
double func__wheel(int32_t i, int32_t passed);
int32_t func__lastbutton(int32_t i, int32_t passed);
int32_t func__lastaxis(int32_t i, int32_t passed);
int32_t func__lastwheel(int32_t i, int32_t passed);
int32_t func_stick(int32_t i, int32_t axis_group, int32_t passed);
int32_t func_strig(int32_t i, int32_t controller, int32_t passed);
void onstrig_setup(int32_t i, int32_t controller, int32_t controller_passed, uint32_t id, int64_t pass);
void sub_strig(int32_t i, int32_t controller, int32_t option, int32_t passed);

// Dispatch is program-specific and remains in qbx.cpp. Copy the event data
// while locked and execute the generated BASIC handler outside the lock.
bool DeviceInput_TakeStrigEvent(uint32_t &id, int64_t &pass);
void DeviceInput_FinishStrigEvent();
void DeviceInput_NotifyPendingStrigEvents();
