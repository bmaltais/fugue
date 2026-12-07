#pragma once

// Every variable a root sets or records (engine/fugue_home.cpp setFugueHome: the changed ones, their FUGUE_BASE_* copies and
// FUGUE_BASE_UNSET), for the tests that save the environment before a function and put it back after. A name left out outlives
// its function, and the next one's result then depends on the order the functions run in.
inline constexpr const char *kFugueHomeVariables[] = {
    "FUGUE_HOME",
    "FUGUE_PROJECT",
    "FUGUE_BASE_UNSET",
    "XDG_CONFIG_HOME",
    "FUGUE_BASE_XDG_CONFIG_HOME",
    "XDG_DATA_HOME",
    "FUGUE_BASE_XDG_DATA_HOME",
    "XDG_STATE_HOME",
    "FUGUE_BASE_XDG_STATE_HOME",
    "XDG_CACHE_HOME",
    "FUGUE_BASE_XDG_CACHE_HOME",
    "XDG_RUNTIME_DIR",
    "FUGUE_BASE_XDG_RUNTIME_DIR",
    "TMPDIR",
    "FUGUE_BASE_TMPDIR",
    "WAYLAND_DISPLAY",
    "FUGUE_BASE_WAYLAND_DISPLAY",
    "DBUS_SESSION_BUS_ADDRESS",
    "FUGUE_BASE_DBUS_SESSION_BUS_ADDRESS",
    "PIPEWIRE_RUNTIME_DIR",
    "FUGUE_BASE_PIPEWIRE_RUNTIME_DIR",
    "PULSE_RUNTIME_PATH",
    "FUGUE_BASE_PULSE_RUNTIME_PATH",
    "CUDA_CACHE_PATH",
    "FUGUE_BASE_CUDA_CACHE_PATH",
    "__GL_SHADER_DISK_CACHE_PATH",
    "FUGUE_BASE___GL_SHADER_DISK_CACHE_PATH",
};
