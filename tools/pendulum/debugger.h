// `pendulum debug`: see debugger.cpp.
#pragma once

#include <istream>

#include "debug/session.h"
#include "wasm/module.h"

namespace pendulum {

// Reads commands from `commands` until it ends or says quit. With `echo`
// every command is printed before its output, so that a transcript of a
// scripted session reads like an interactive one. The session must have
// been started.
int run_debugger(Session& session, const Module& module, Instance& instance, std::istream& commands, bool echo);

}  // namespace pendulum
