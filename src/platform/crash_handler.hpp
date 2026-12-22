#pragma once

#include <filesystem>
#include <string>

namespace osc::platform {

/// Install process-wide crash reporting. Idempotent.
///
/// POSIX: SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT write a report and backtrace
/// to stderr (on an alternate stack, so stack overflows are reported too):
/// the signal, a fault's address and, on Linux, the faulting PC first, then
/// the backtrace, which a smashed stack can keep from being walked. Then they
/// re-raise with the default action so core dumps and the "killed by
/// signal" exit status are preserved. SIGPIPE is ignored: a peer that
/// vanishes must surface as a failed send, not kill the game.
///
/// Windows: an unhandled-exception filter reports the exception code and
/// address to stderr and lets the process terminate.
///
/// The handler deliberately does not touch the logger: a fault inside a
/// logging call would deadlock on the logger's mutex. Loggers should flush
/// warnings and errors eagerly instead (see osc::log::init).
void install_crash_handler();

/// Install a per-thread alternate signal stack (POSIX) so stack overflows on
/// background threads (sim thread, worker pool) still produce a crash report.
/// Safe to call more than once per thread; no-op on Windows.
void install_thread_crash_stack();

/// Also write each crash's report into `dir` (M228b), as
/// crash-<unix time>-<pid>.txt, headed by `header` (the build, the log's
/// path). The folder is made now and the path kept, so the handler only
/// opens and writes. An empty `dir` stops it.
void set_crash_report_dir(const std::filesystem::path& dir, const std::string& header);

/// Crash now, as a fault would (--simulate-crash), so crash reporting can be
/// checked end to end.
[[noreturn]] void crash_for_test();

/// POSIX: the function the handler walks the stack with, backtrace()'s
/// signature (null: backtrace() again). A test's can fault, as the unwinder
/// does on a stack a wild call smashed: the report's summary (the signal,
/// the fault address, the faulting PC) is written before it runs.
using UnwinderForTest = int (*)(void** frames, int size);
void set_unwinder_for_test(UnwinderForTest unwinder);

} // namespace osc::platform
