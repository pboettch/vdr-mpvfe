// SPDX-License-Identifier: GPL-2.0-or-later
//
// macOS: mpv's video outputs open and drive their window through AppKit,
// which only works from the main thread while it runs the Cocoa event loop.
#pragma once

#include <functional>

namespace vdrfe {

// Runs `client` on a worker thread while the main thread runs the Cocoa
// event loop; returns the client's exit code once it has finished. Call it
// from main() only.
int run_with_cocoa_loop(std::function<int()> client);

} // namespace vdrfe
