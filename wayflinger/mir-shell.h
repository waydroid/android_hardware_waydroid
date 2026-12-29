#pragma once
// The part of Mir's mir-shell-unstable-v1 that we use. Version 2 lets a window name the
// orientations it supports, and the shell turns only to those while it is in front.
#include <wayland-client.h>

struct mir_shell_v1;
struct mir_regular_surface_v1;

namespace mir_shell {
inline const wl_message surfaceRequests[] = {{"destroy", "", nullptr},
                                             {"set_orientation_mask", "2u", nullptr}};
inline const wl_interface surfaceInterface = {"mir_regular_surface_v1", 2, 2, surfaceRequests,
                                              0, nullptr};
inline const wl_interface* surfaceTypes[] = {&surfaceInterface, &wl_surface_interface};
// Requests we never send still count for the opcodes.
inline const wl_message requests[] = {{"get_regular_surface", "no", surfaceTypes},
                                      {"get_floating_regular_surface", "", nullptr},
                                      {"get_dialog_surface", "", nullptr},
                                      {"get_satellite_surface", "", nullptr},
                                      {"create_positioner", "", nullptr},
                                      {"destroy", "", nullptr}};
inline const wl_interface interface = {"mir_shell_v1", 2, 6, requests, 0, nullptr};

inline wl_proxy* proxy(void* object) { return static_cast<wl_proxy*>(object); }

inline mir_regular_surface_v1* regularSurface(mir_shell_v1* shell, wl_surface* surface) {
    return reinterpret_cast<mir_regular_surface_v1*>(
            wl_proxy_marshal_flags(proxy(shell), 0, &surfaceInterface, 2, 0, nullptr, surface));
}
inline void setOrientations(mir_regular_surface_v1* surface, uint32_t mask) {
    wl_proxy_marshal_flags(proxy(surface), 1, nullptr, 2, 0, mask);
}
inline void destroy(mir_regular_surface_v1* surface) {
    wl_proxy_marshal_flags(proxy(surface), 0, nullptr, 2, WL_MARSHAL_FLAG_DESTROY);
}
inline void destroy(mir_shell_v1* shell) {
    wl_proxy_marshal_flags(proxy(shell), 5, nullptr, 2, WL_MARSHAL_FLAG_DESTROY);
}
}  // namespace mir_shell
