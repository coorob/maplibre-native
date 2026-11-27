#pragma once

#include <functional>

namespace mbgl {
namespace platform {

/// Called when a thread is created
void attachThread();

/// Called when a thread is destroyed
void detachThread();

void runTask(const std::function<void()>& task);

} // namespace platform
} // namespace mbgl
