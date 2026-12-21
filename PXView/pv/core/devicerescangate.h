#ifndef PXVIEW_CORE_DEVICERESCANGATE_H
#define PXVIEW_CORE_DEVICERESCANGATE_H

/*
 * This file is part of the PXView project.
 * PXView is based on DSView.
 * PXView is based on PulseView.
 *
 * Copyright (C) 2013 DreamSourceLab <support@dreamsourcelab.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */

#include <functional>
#include <utility>

#include "pv/core/eventbus.h"
#include "pv/interface/events.h"

namespace pv {
namespace core {

/**
 * DeviceRescanGate — keeps device rescans out of a running capture.
 *
 * A rescan runs every driver's scan(). Several of them (pxlogic, testo, ...)
 * libusb_open() each device on the bus and read its string descriptors,
 * including the one we are streaming from. On macOS with a PX-Logic 32 that
 * kills or stalls the in-flight bulk transfers. Any USB device can trigger it,
 * since the hotplug callback is registered with MATCH_ANY.
 *
 * Requests made during a capture are merged into one rescan, which runs after
 * the capture. Every way a capture can end (auto stop, manual stop, stop
 * between repeat frames, forced release) releases the capture owner, so
 * CaptureOwnerChanged is the trigger.
 *
 * Main thread only. Must not outlive the EventBus.
 */
class DeviceRescanGate {
public:
  DeviceRescanGate(EventBus *bus, std::function<bool()> is_capturing,
                   std::function<void()> rescan)
      : _is_capturing(std::move(is_capturing)), _rescan(std::move(rescan)),
        _subscription(bus->subscribe<interface::CaptureOwnerChanged>(
            [this](const interface::CaptureOwnerChanged &) { run_pending(); })) {}

  // Returns true if a capture is running; the rescan then runs after it.
  // Returns false if the caller may scan right away.
  bool defer_if_capturing() {
    if (!_is_capturing())
      return false;
    _pending = true;
    return true;
  }

private:
  void run_pending() {
    // The event is asynchronous, so the next capture (or repeat frame) may
    // already be running. Stay pending; its end triggers this again.
    if (!_pending || _is_capturing())
      return;
    _pending = false;
    _rescan();
  }

  std::function<bool()> _is_capturing;
  std::function<void()> _rescan;
  bool _pending = false;
  Subscription _subscription;
};

} // namespace core
} // namespace pv

#endif // PXVIEW_CORE_DEVICERESCANGATE_H
