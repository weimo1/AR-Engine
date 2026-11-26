#include "runtime/EnvironmentTypes.h"

namespace {

ar::runtime::EnvironmentRequest makeRequest() {
    ar::runtime::EnvironmentRequest req{};
    req.kind = ar::runtime::EnvironmentSourceKind::Preset;
    req.preset = ar::render::EnvironmentPreset::Directional;
    return req;
}

ar::runtime::EnvironmentStatus makeStatus() {
    ar::runtime::EnvironmentStatus status{};
    status.state = ar::runtime::EnvironmentLoadState::Idle;
    return status;
}

} // namespace
