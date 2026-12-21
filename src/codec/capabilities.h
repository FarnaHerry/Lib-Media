#pragma once

#include "common.h"
#include <algorithm>

namespace huxerui::media::detail {
enum class CapabilityKind { AudioDecoder, VideoDecoder, AudioEncoder, VideoEncoder };
using CapabilitySnapshot = std::variant<AudioDecoderCapabilities, VideoDecoderCapabilities,
    AudioEncoderCapabilities, VideoEncoderCapabilities>;
using CapabilityResult = CodecResult<CapabilitySnapshot>;
using CapabilityCompletion = std::function<void(CapabilityResult)>;

// Candidates and library bounds come from the existing codec contracts; platform evidence starts unknown.
CapabilitySnapshot DefaultCapabilities(CapabilityKind kind);

void SetUnavailable(CapabilitySnapshot& snapshot, std::string diagnostic);

template<class T> CodecResult<T> ApplyAudioProbe(
    T snapshot, std::uint32_t sample_rate, CodecResult<void> result) {
  using R = CodecResult<T>;
  if (result.Succeeded()) {
    snapshot.availability = CodecSupport::Supported;
    const auto rate = std::ranges::find(snapshot.sample_rates, sample_rate, &CodecCapability<std::uint32_t>::value);
    if (rate != snapshot.sample_rates.end()) rate->support = CodecSupport::Supported;
  } else {
    auto error = std::move(result).Error();
    if (error.code == CodecErrorCode::InvalidArgument) return R::Failure(std::move(error));
    // A rejected configuration says nothing about other rates, layouts, or bitstreams.
    snapshot.diagnostic = std::move(error.message);
  }
  return R::Success(std::move(snapshot));
}

template<class T> void SetSupport(std::vector<CodecCapability<T>>& values, CodecSupport support) {
  for (auto& value : values) value.support = support;
}
using CapabilitiesQuery = std::function<CapabilityResult(CapabilityKind)>;
#ifdef __EMSCRIPTEN__
// JS owns late promises. These calls stay on the event loop and never invoke application callbacks.
unsigned StartCapabilitiesQuery(CapabilityKind kind);

std::optional<CapabilityResult> PollCapabilitiesQuery(unsigned id, CapabilityKind kind);

CodecResult<void> CloseCapabilitiesQuery(unsigned id);
#else
// Platform calls and all temporary platform objects are confined to the query worker.
CapabilityResult QueryPlatformCapabilities(CapabilityKind kind);
#endif

void RunCapabilitiesQuery(CapabilityKind kind, CapabilityCompletion completion, CapabilitiesQuery query = {});
} // namespace huxerui::media::detail
