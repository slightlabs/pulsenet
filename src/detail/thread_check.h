// Thread-affinity check for handles (CC-01). Not installed.
#pragma once

#include "pulsenet/event_manager.h"

#include <cassert>

// A handle's methods run on its loop's thread; calling one from another
// thread is undefined. Debug builds assert. A handle whose loop has been
// destroyed (loop pointer null) is inert and may be used from any thread.
#define PULSE_ASSERT_OWNER_THREAD(loopPtr) assert((loopPtr) == nullptr || (loopPtr)->isInLoopThread())
