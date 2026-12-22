#pragma once
// RAII and casts for GLib/GTK handles: C callbacks and raw handles are the toolkit's API, so they
// are wrapped here once instead of being spread through the host.

#include <glib-object.h>

#include <memory>
#include <string>

namespace sumeru::gui {

/// Drops one GObject reference.
struct GObjectUnref {
  /// @param object a GObject. @return nothing.
  void operator()(gpointer object) const { g_object_unref(object); }
};

/// An owned GObject reference.
template <class T>
using GObj = std::unique_ptr<T, GObjectUnref>;

/// Frees memory GLib handed over (strings from g_strdup and friends).
struct GFree {
  /// @param memory GLib-allocated memory. @return nothing.
  void operator()(gpointer memory) const { g_free(memory); }
};

/// An owned GLib string.
using GText = std::unique_ptr<char, GFree>;

/// @param error a GError the caller now owns (may be null). @return its message; the error is freed.
inline std::string take_message(GError* error) {
  const std::unique_ptr<GError, decltype(&g_error_free)> owned{error, &g_error_free};
  return owned && owned->message != nullptr ? owned->message : "unknown error";
}

/// GObject instances are C structs that "inherit" by embedding, so C++ can't convert between them;
/// GLib's own cast macros are C-style casts. @param object any GObject instance (passed as
/// gpointer). @return it as a T, checked at runtime by the GLib function it is passed to.
template <class T>
T* as(gpointer object) {
  return static_cast<T*>(object);
}

/// @param instance a GObject. @param signal signal name. @param handler C handler whose signature
/// matches the signal's. @param data handler's user data. @return the handler id.
template <class F>
gulong connect(gpointer instance, const char* signal, F* handler, gpointer data) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- GLib takes every handler as GCallback
  return g_signal_connect_data(instance, signal, reinterpret_cast<GCallback>(handler), data, nullptr,
                               GConnectFlags{});
}

}  // namespace sumeru::gui
