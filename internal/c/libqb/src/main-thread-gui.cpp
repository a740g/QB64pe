#include "libqb-common.h"

#include "game_controller.h"
#include "glut-emu.h"
#include "gui.h"
#include "keyboard.h"
#include "logging.h"
#include "main-thread.h"
#include "mouse.h"
#include "thread.h"
#include "window.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>

// FIXME: These extern variable and function definitions should probably go
// somewhere more global so that they can be referenced by libqb.cpp
extern int32_t framebufferobjects_supported;

extern void MAIN_LOOP(void *);
extern void GLUT_EXIT_FUNC();
extern void GLUT_DISPLAY_REQUEST();
extern void GLUT_IDLE_FUNC();

static void GLUT_REFRESH_FUNC() {
    // An exposed drawable needs the last frame even when the BASIC program
    // has not called _DISPLAY again. Only a damage refresh bypasses the idle
    // fast path. Do not report this as a BASIC _RESIZE or rebuild its frame.
    if (GLUTEmu_WindowIsDamageRefresh())
        os_resize_event = 1;
    GLUT_DISPLAY_REQUEST();
}

static void GLUT_WINDOW_FOCUS_FUNC(bool focused) {
    GLUT_KEYBOARD_FOCUS_FUNC(focused);
    GLUT_MOUSE_FOCUS_FUNC(focused);
}

// Performs all of the FreeGLUT initialization except for calling glutMainLoop()
static void initialize_glut() {
    if (!GLUTEmu_Initialize()) {
        gui_alert("Failed to initialize GLFW");
        exit(EXIT_FAILURE);
    }

    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::FramebufferSamples, 4);
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::FramebufferDoubleBuffer, true);
#if defined(QB64_LINUX)
    // The current Linux build uses GLFW X11.  SCALE_TO_MONITOR multiplies the
    // native X11 window size at creation by Xft.dpi/96 (before libqb resizes
    // the window itself). Keep pixel-accurate dimensions like the GLUT IDE.
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::WindowScaleToMonitor, false);
#else
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::WindowScaleToMonitor, true);
#endif
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::WindowScaleFramebuffer, true);
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::WindowVisible, !screen_hide);
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::Win32ShowDefault, !screen_hide);
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::Win32KeyboardMenu, false);
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::macOSCocoaGraphicsSwitching, true);
    GLUTEmu_WindowSetHint(GLUTEmu_WindowHint::WindowResizable, ScreenResize != 0);

    if (!GLUTEmu_WindowCreate(Window_DefaultWidth, Window_DefaultHeight)) {
        gui_alert("Failed to initialize window");
        exit(EXIT_FAILURE);
    }

    if (GLAD_GL_EXT_framebuffer_object) {
        framebufferobjects_supported = 1;

        libqb_log_trace("GLAD_GL_EXT_framebuffer_object supported");
    }

    // GLFW_TODO: check implementation - glutInitDisplayMode(GLUT_RGB | GLUT_DOUBLE | GLUT_DEPTH | GLUT_MULTISAMPLE);
    glEnable(GL_MULTISAMPLE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

    GLUTEmu_WindowSetCloseFunction(GLUT_EXIT_FUNC);
    GLUTEmu_WindowSetFramebufferResizedFunction(GLUT_FRAMEBUFFER_RESIZE_FUNC);
    GLUTEmu_WindowSetResizedFunction(GLUT_RESIZE_FUNC);
    //   GLFW_TODO: Maximize/Minimize handling
    GLUTEmu_WindowSetFocusedFunction(GLUT_WINDOW_FOCUS_FUNC);
    GLUTEmu_WindowSetRefreshFunction(GLUT_REFRESH_FUNC);
    GLUTEmu_WindowSetIdleFunction(GLUT_IDLE_FUNC);

    GLUTEmu_KeyboardSetButtonFunction(GLUT_KEYBOARD_BUTTON_FUNC);
    GLUTEmu_KeyboardSetCharacterFunction(GLUT_KEYBOARD_CHARACTER_FUNC);

    GLUTEmu_MouseSetButtonFunction(GLUT_MOUSE_BUTTON_FUNC);
    GLUTEmu_MouseSetPositionFunction(GLUT_MOUSE_POSITION_FUNC);
    GLUTEmu_MouseSetScrollFunction(GLUT_MOUSE_SCROLL_FUNC);
    GLUTEmu_MouseSetNotifyFunction(GLUT_MOUSE_NOTIFY_FUNC);

    GLUTEmu_DropSetFilesFunction(GLUT_DROPFILES_FUNC);

    // GLFW_TODO: Plug TermEmu_Update into GLUTEmu's main loop
    // GLUTEmu_SystemSetPollFunction(TermEmu_Update);
}

static std::atomic_bool glut_is_started{false};
// True only on the initial thread that owns GLUT. thread_local avoids any
// platform-specific thread-ID API and works on Windows, Linux and macOS.
static thread_local bool current_thread_owns_glut;
static std::mutex ownerStateMutex;
static std::condition_variable ownerStateChanged;
static bool showRequested;

void libqb_start_glut_thread() {
    if (glut_is_started)
        return;

    if (libqb_is_glut_thread()) {
        initialize_glut();
        std::lock_guard lock(ownerStateMutex);
        glut_is_started = true;
        ownerStateChanged.notify_all();
        return;
    }

    std::unique_lock lock(ownerStateMutex);
    showRequested = true;
    ownerStateChanged.notify_all();
    ownerStateChanged.wait(lock, [] { return glut_is_started.load(); });
}

// Checks whether the GLUT thread is running
bool libqb_is_glut_up() {
    return glut_is_started;
}

bool libqb_is_glut_thread() {
    return current_thread_owns_glut;
}

void libqb_glut_presetup() {
    current_thread_owns_glut = true;
    GLUTEmu_Prepare();

    if (!screen_hide) {
        initialize_glut(); // Initialize GLUT if the screen isn't hidden
        glut_is_started = true;
    } else if (GameController_Enabled()) {
        // GLFW can poll joysticks before creating a window. If the native
        // display is unavailable, keep running and retry when _SCREENSHOW
        // or a desktop query requests graphical initialization.
        GLUTEmu_Initialize();
    }
}

void libqb_start_main_thread() {
    // Start the 'MAIN_LOOP' in a separate thread, as GLUT has to run on the
    // initial thread.
    struct libqb_thread *main_loop = libqb_thread_new();
    libqb_thread_start(main_loop, MAIN_LOOP, NULL);

    // Initially hidden programs must still service native controllers and
    // owner-thread requests, including exit, before _SCREENSHOW creates a window.
    while (!glut_is_started) {
        GLUTEmu_ServiceDeviceInput();

        std::unique_lock lock(ownerStateMutex);
        if (showRequested) {
            lock.unlock();
            initialize_glut();
            lock.lock();
            glut_is_started = true;
            ownerStateChanged.notify_all();
            break;
        }

        const auto pending = [] { return showRequested || GLUTEmu_HasPendingWork(); };
        if (GameController_Running())
            ownerStateChanged.wait_for(lock, std::chrono::milliseconds(8), pending);
        else
            ownerStateChanged.wait(lock, pending);
    }

    GLUTEmu_MainLoop();
}

void libqb_wake_main_thread() {
    std::lock_guard lock(ownerStateMutex);
    ownerStateChanged.notify_all();
}

// GLFW must be terminated by its owner even before a window has been created.
void libqb_exit(int exitcode) {
    GLUTEmu_ProgramExit(exitcode);
}
