#pragma once

#include "common.h"

namespace huxerui::media::detail {

// Parameter sets belong to one decoding sequence. The demuxer's original record remains immutable.
struct NalParameters {
  bool hevc;
  unsigned length;
  std::vector<Bytes> sets;

  static NalParameters Read(CodecId codec, std::span<const std::byte> record);

  bool Complete() const;

  bool Update(std::span<const std::byte> nal);

  Bytes Record() const;
};

struct NalSample {
  bool random_access = false;
  bool headers = false;
  bool rasl = false;
  bool leading = false;
  bool suppress_rasl = false;
};

// Removes in-band configuration for fixed-format platform decoders. The record changes only at a sync boundary.
struct NalUpdate {
  Bytes picture;
  Bytes configuration;
};
NalUpdate ExtractParameters(CodecId codec, std::span<const std::byte> record, std::span<const std::byte> packet);
} // namespace huxerui::media::detail
