// Reconcile logical capture with the platform; only transitions change cursor visibility.
#pragma once
namespace nc {
template<class Platform>
void reconcileCapture(bool requested, bool allowed, bool& captured, Platform& platform) {
  const bool on = requested && allowed;
  const bool changed = on != captured;
  captured = on;
  if (on) {
    platform.confine();
    if (changed) platform.hide();
  } else if (changed) {
    platform.release();
    platform.show();
  }
}
}
