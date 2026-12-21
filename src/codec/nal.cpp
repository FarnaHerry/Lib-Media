#include "nal.h"
#include "hevc.h"

#include <algorithm>
#include <stdexcept>

namespace huxerui::media::detail {
namespace {
unsigned Type(HevcBytes nal, bool hevc) {
  if (nal.empty()) throw std::invalid_argument("Empty NAL unit");
  return hevc ? HevcNalType(nal) : std::to_integer<unsigned>(nal.front()) & 31;
}

unsigned Group(HevcBytes nal, bool hevc) {
  return Type(nal, hevc) - (hevc ? 32u : 7u);
}
}

NalParameters NalParameters::Read(CodecId codec, HevcBytes record) {
  if (codec == CodecId::Hevc) {
    const auto parsed = ParseHevcConfiguration(record, false, true);
    NalParameters result{true, parsed.length, {}};
    for (auto nal : parsed.parameters) result.sets.emplace_back(nal.begin(), nal.end());
    return result;
  }
  auto parsed = ParseAvc(record, true);
  if (!parsed.Succeeded()) throw std::invalid_argument(parsed.Error().message);
  return {false, parsed->length_size, std::move(parsed->parameters)};
}

bool NalParameters::Complete() const {
  unsigned mask = 0;
  for (const auto& set : sets) mask |= 1u << Group(set, hevc);
  return mask == (hevc ? 7u : 3u);
}

bool NalParameters::Update(HevcBytes nal) {
  if (nal.size() > 65535 || Group(nal, hevc) >= (hevc ? 3u : 2u))
    throw std::invalid_argument("Invalid video parameter set");
  if (std::ranges::any_of(sets, [&](const auto& set) { return std::ranges::equal(set, nal); })) return false;
  const auto id = ParameterSetId(nal, hevc);
  std::size_t size = nal.size();
  Bytes* previous = nullptr;
  for (auto& set : sets) {
    if (Type(set, hevc) == Type(nal, hevc) && ParameterSetId(set, hevc) == id) {
      previous = &set;
    } else size += set.size();
  }
  if (size > 65536 || (!previous && sets.size() >= 286))
    throw std::invalid_argument("Video parameter sets exceed their bounds");
  if (previous) previous->assign(nal.begin(), nal.end());
  else sets.emplace_back(nal.begin(), nal.end());
  return true;
}

Bytes NalParameters::Record() const {
  if (!Complete()) throw std::invalid_argument("Missing video parameter sets at random access");
  const auto& sps = *std::ranges::find_if(sets, [&](const auto& set) { return Type(set, hevc) == (hevc ? 33u : 7u); });
  Bytes record{std::byte{1}};
  if (hevc) {
    const auto info = ReadHevcSequence(sps);
    if (info.luma_bits != info.chroma_bits || (info.luma_bits != 8 && info.luma_bits != 10))
      throw std::invalid_argument("Unsupported HEVC bit depth");
    record.insert(record.end(), info.profile.begin(), info.profile.end());
    record.insert(record.end(), {std::byte{0xf0}, {}, std::byte{0xfc}, std::byte(0xfc | info.chroma_format),
        std::byte(0xf8 | (info.luma_bits - 8)), std::byte(0xf8 | (info.chroma_bits - 8)), {}, {},
        std::byte((info.temporal_layers << 3) | (unsigned(info.temporal_id_nested) << 2) | (length - 1)), std::byte{3}});
  } else {
    if (sps.size() < 4) throw std::invalid_argument("Truncated AVC SPS");
    record.insert(record.end(), sps.begin() + 1, sps.begin() + 4);
    record.push_back(std::byte(0xfc | (length - 1)));
  }
  for (unsigned i = 0; i < (hevc ? 3u : 2u); ++i) {
    if (hevc) record.insert(record.end(), {std::byte(0xa0 | i), {}});
    const auto index = record.size();
    record.push_back({});
    unsigned count = 0;
    for (const auto& set : sets) {
      if (Group(set, hevc) != i) continue;
      if (++count > (!hevc && !i ? 31u : 255u)) throw std::invalid_argument("Too many video parameter sets");
      if (set.size() > 65535 || record.size() + 2 + set.size() > 65536)
        throw std::invalid_argument("Video configuration exceeds 64 KiB");
      record.insert(record.end(), {std::byte(set.size() >> 8), std::byte(set.size())});
      record.insert(record.end(), set.begin(), set.end());
    }
    record[index] = std::byte(count | (!hevc && !i ? 0xe0u : 0u));
  }
  if (!hevc && sps[1] == std::byte{100}) record.insert(record.end(), {std::byte{253}, std::byte{248}, std::byte{248}, {}});
  if (record.size() > 65536) throw std::invalid_argument("Video configuration exceeds 64 KiB");
  return record;
}

NalUpdate ExtractParameters(CodecId codec, HevcBytes record, HevcBytes packet) {
  auto params = NalParameters::Read(codec, record);
  NalUpdate result;
  bool changed = false, picture = false;
  std::size_t header_bytes = 0;
  while (!packet.empty()) {
    if (packet.size() < params.length) throw std::invalid_argument("Truncated NAL length");
    unsigned size = 0;
    for (auto b : packet.first(params.length)) size = (size << 8) | std::to_integer<unsigned>(b);
    if (!size || size > packet.size() - params.length) throw std::invalid_argument("Invalid NAL length");
    auto nal = packet.subspan(params.length, size);
    const auto type = Type(nal, params.hevc);
    if (Group(nal, params.hevc) < (params.hevc ? 3u : 2u)) {
      header_bytes += size;
      if (header_bytes > 65536 || picture) throw std::invalid_argument("Oversized or misplaced video parameter sets");
      changed |= params.Update(nal);
    } else {
      picture |= params.hevc ? type < 32 : type == 1 || type == 5;
      result.picture.insert(result.picture.end(), packet.begin(), packet.begin() + params.length + size);
    }
    packet = packet.subspan(params.length + size);
  }
  if (changed) result.configuration = params.Record();
  return result;
}

} // namespace huxerui::media::detail
