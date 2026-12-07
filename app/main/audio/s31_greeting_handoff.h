#pragma once

#include <atomic>

// A local wake fences starts issued for an older scope until its own
// scope is published. Only a start admitted by that scope can preempt a prompt.
namespace S31GreetingHandoff {
inline std::atomic<bool> peer{false};
inline std::atomic<bool> binding_wake{false};
inline std::atomic<bool> admitted_start{false};
inline std::atomic<bool> question_cue_immediate{false};
}
