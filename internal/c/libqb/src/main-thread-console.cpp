// Console-only programs never initialize GLFW or its controller subsystem.

#include "libqb-common.h"

#include "main-thread.h"
#include <cstdlib>

// FIXME: Put this definition somewhere else
extern void MAIN_LOOP(void *);

void libqb_glut_presetup() {}

void libqb_start_main_thread() {
    // Because GLUT is not used, we can just run MAIN_LOOP without creating a
    // new thread for it.
    MAIN_LOOP(NULL);
}

void libqb_start_glut_thread() {}

bool libqb_is_glut_up() {
    return false;
}

bool libqb_is_glut_thread() {
    return false;
}

void libqb_wake_main_thread() {}

void libqb_exit(int code) {
    exit(code);
}
