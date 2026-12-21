#include "mp4.h"
#include "framed_audio.h"
#include "import.h"

namespace huxerui::media {
namespace {
using namespace detail;
using Requirement = MediaMuxer::OutputRequirement;

Requirement Validate(ContainerFormat format, std::span<const MediaTrack> tracks, const MediaMuxerOptions& options) {
  const auto layout = options.layout;
  const bool mp4 = format == ContainerFormat::Mp4 || format == ContainerFormat::Mov;
  if (options.matroska_metadata && format != ContainerFormat::Matroska)
    Fail(ContainerErrorCode::Unsupported, "Matroska metadata requires Matroska output");
  if (options.ebml_timestamp_scale) {
    if (format != ContainerFormat::Matroska && format != ContainerFormat::WebM)
      Fail(ContainerErrorCode::Unsupported, "The EBML timestamp scale requires Matroska or WebM output");
    if (options.ebml_timestamp_scale->count() <= 0)
      Fail(ContainerErrorCode::InvalidArgument, "EBML timestamp scale must be positive");
  }
  if (tracks.empty()) Fail(ContainerErrorCode::InvalidArgument, "A container needs at least one track");
  if (tracks.size() > MaxContainerTracks) Fail(ContainerErrorCode::LimitExceeded, "Too many output tracks");
  for (auto it = tracks.begin(); it != tracks.end(); ++it) {
    if (!it->id || std::ranges::find(std::ranges::subrange(tracks.begin(), it), it->id, &MediaTrack::id) != it)
      Fail(ContainerErrorCode::InvalidArgument, "Output track IDs must be nonzero and unique");
    if (it->descriptions.empty()) Fail(ContainerErrorCode::InvalidArgument, "An output track needs a sample description");
    if (it->descriptions.size() > MaxMp4Descriptions)
      Fail(ContainerErrorCode::LimitExceeded, "Too many output sample descriptions");
    if (!mp4 && format != ContainerFormat::AnnexB && it->descriptions.size() != 1)
      Fail(ContainerErrorCode::Unsupported, "Output format requires a single sample description per track");
    if (it->timescale == 0) Fail(ContainerErrorCode::InvalidArgument, "Zero output track timescale");
    if (it->seek_preroll && (!it->seek_preroll->timescale || it->seek_preroll->ticks < 0))
      Fail(ContainerErrorCode::InvalidArgument, "Invalid track seek preroll");
    if (it->seek_preroll && it->seek_preroll->ticks &&
        format != ContainerFormat::Matroska && format != ContainerFormat::WebM && format != ContainerFormat::Ogg)
      Fail(ContainerErrorCode::Unsupported, "Output format cannot retain track seek preroll");
    if (!it->edits.empty() && !mp4 && format != ContainerFormat::Caf)
      Fail(ContainerErrorCode::Unsupported, "Output format cannot retain the supplied presentation edits");
    if (!it->references.empty() && format != ContainerFormat::Mov)
      Fail(ContainerErrorCode::Unsupported, "Output format cannot retain QuickTime track references");
    for (const auto& description : it->descriptions) {
      if (description.initialization_data.size() > 65536)
        Fail(ContainerErrorCode::LimitExceeded, "Output track configuration exceeds 64 KiB");
      if (description.pixel_aspect_ratio || !description.video_extensions.empty()) {
        if (it->kind != TrackKind::Video) Fail(ContainerErrorCode::InvalidArgument, "Visual metadata requires a video track");
        if (!mp4) Fail(ContainerErrorCode::Unsupported, "Output format cannot retain the supplied visual metadata");
      }
    }
  }
  if (options.audio_metadata) {
    if (format != ContainerFormat::Flac && format != ContainerFormat::Mp3 &&
        (format != ContainerFormat::Mp4 || tracks.size() != 1 || tracks.front().kind != TrackKind::Audio ||
         layout == ContainerLayout::Fragmented))
      Fail(ContainerErrorCode::Unsupported, "Output format cannot retain the supplied audio tags");
    ValidateAudioMetadata(*options.audio_metadata);
  }
  if (layout != ContainerLayout::Default && (format != ContainerFormat::Mp4 ||
      (layout != ContainerLayout::Fragmented && layout != ContainerLayout::FastStart)))
    Fail(ContainerErrorCode::Unsupported, "Unsupported output layout");
  switch (format) {
    case ContainerFormat::Srt:
    case ContainerFormat::WebVtt:
      ValidateSubtitle(tracks, format);
      return Requirement::SequentialWrite;
    case ContainerFormat::AnnexB:
      ValidateAnnexB(tracks);
      return Requirement::SequentialWrite;
    case ContainerFormat::MpegTs:
    case ContainerFormat::Avi:
      Fail(ContainerErrorCode::Unsupported, "This format is available for import");
    case ContainerFormat::Wave:
    case ContainerFormat::Wave64:
    case ContainerFormat::Rf64:
      ValidateWave(tracks);
      return Requirement::RandomWrite;
    case ContainerFormat::Aiff:
      ValidateAiff(tracks);
      return Requirement::RandomWrite;
    case ContainerFormat::Caf:
      ValidateCaf(tracks);
      return Requirement::RandomWrite;
    case ContainerFormat::Adts:
      ValidateAdts(tracks);
      return Requirement::SequentialWrite;
    case ContainerFormat::Ogg:
      ValidateOgg(tracks);
      return Requirement::SequentialWrite;
    case ContainerFormat::Mp4:
    case ContainerFormat::Mov:
      ValidateMp4(format, tracks, options);
      if (layout == ContainerLayout::FastStart) return Requirement::RandomReadWrite;
      return layout == ContainerLayout::Fragmented ? Requirement::SequentialWrite : Requirement::RandomWrite;
    case ContainerFormat::Matroska:
    case ContainerFormat::WebM:
      ValidateMatroska(format, tracks, options);
      return Requirement::SequentialWrite;
    case ContainerFormat::Flac:
      ValidateFlac(tracks);
      return Requirement::RandomWrite;
    case ContainerFormat::Mp3:
      ValidateMp3(tracks);
      return Requirement::RandomWrite;
  }
  Fail(ContainerErrorCode::Unsupported, "Unsupported output container");
}

std::unique_ptr<ContainerWriter> OpenWriter(ContainerOutput output, ContainerFormat format,
                                            std::span<const MediaTrack> tracks, const MediaMuxerOptions& options) {
  const auto requirement = Validate(format, tracks, options);
  if (requirement != Requirement::SequentialWrite && !output.Random())
    Fail(ContainerErrorCode::NeedRandomAccess, "This container layout requires random writes");
  if (requirement == Requirement::RandomReadWrite) output.RequireReadable();
  switch (format) {
    case ContainerFormat::Srt:
    case ContainerFormat::WebVtt: return OpenSubtitleWriter(std::move(output), tracks, format);
    case ContainerFormat::MpegTs:
    case ContainerFormat::Avi: break;
    case ContainerFormat::AnnexB: return OpenAnnexBWriter(std::move(output), tracks);
    case ContainerFormat::Wave:
    case ContainerFormat::Wave64:
    case ContainerFormat::Rf64: return OpenWaveWriter(std::move(output), format, tracks);
    case ContainerFormat::Aiff: return OpenAiffWriter(std::move(output), tracks);
    case ContainerFormat::Caf: return OpenCafWriter(std::move(output), tracks);
    case ContainerFormat::Adts: return OpenAdtsWriter(std::move(output), tracks);
    case ContainerFormat::Ogg: return OpenOggWriter(std::move(output), tracks);
    case ContainerFormat::Mp4:
    case ContainerFormat::Mov: return OpenMp4Writer(std::move(output), format, tracks, options);
    case ContainerFormat::Matroska:
    case ContainerFormat::WebM: return OpenMatroskaWriter(std::move(output), format, tracks, options);
    case ContainerFormat::Flac: return OpenFlacWriter(std::move(output), tracks, options.audio_metadata);
    case ContainerFormat::Mp3: return OpenMp3Writer(std::move(output), tracks, options.audio_metadata);
  }
  Fail(ContainerErrorCode::Unsupported, "Unsupported output container");
}
} // namespace

MediaMuxer::MediaMuxer(std::unique_ptr<ContainerWriter> writer) : writer_(std::move(writer)) {}
MediaMuxer::MediaMuxer(MediaMuxer&&) noexcept = default;
MediaMuxer& MediaMuxer::operator=(MediaMuxer&&) noexcept = default;
MediaMuxer::~MediaMuxer() = default;

ContainerResult<MediaMuxer::OutputRequirement> MediaMuxer::ValidateOutput(
    ContainerFormat format, std::span<const MediaTrack> tracks, const MediaMuxerOptions& options) {
  return ContainerCall<OutputRequirement>([&] { return Validate(format, tracks, options); });
}

ContainerResult<MediaMuxer> MediaMuxer::Open(
    OutputStream output, ContainerFormat format, std::span<const MediaTrack> tracks, const MediaMuxerOptions& options) {
  return ContainerCall<MediaMuxer>([&] {
    return MediaMuxer(OpenWriter(ContainerOutput(std::move(output)), format, tracks, options));
  });
}

ContainerResult<MediaMuxer> MediaMuxer::Open(
    RandomAccessStream output, ContainerFormat format, std::span<const MediaTrack> tracks, const MediaMuxerOptions& options) {
  return ContainerCall<MediaMuxer>([&] {
    return MediaMuxer(OpenWriter(ContainerOutput(std::move(output)), format, tracks, options));
  });
}

ContainerResult<std::optional<std::uint32_t>> MediaMuxer::TryWrite(const ContainerPacket& packet) {
  auto result = ContainerCall<std::optional<std::uint32_t>>([&] {
    if (!writer_) Fail(ContainerErrorCode::InvalidState, "Container output session is closed");
    const auto index = PacketTrack(writer_->tracks, packet.track_id);
    if (writer_->ended[index]) Fail(ContainerErrorCode::InvalidState, "Container output track has ended");
    const auto size = packet.data.AsBytes().size();
    if (!size && writer_->tracks[index].kind != TrackKind::Subtitle)
      Fail(ContainerErrorCode::InvalidArgument, "Empty container packet");
    if (size > MaxContainerPacket) Fail(ContainerErrorCode::LimitExceeded, "Container packet exceeds 16 MiB");
    if (!packet.sample_description_index || (packet.pts && !packet.pts->timescale) || (packet.dts && !packet.dts->timescale) ||
        (packet.duration && (!packet.duration->timescale || packet.duration->ticks < 0)) ||
        (packet.discard_padding && !packet.discard_padding->timescale))
      Fail(ContainerErrorCode::InvalidArgument, "Invalid container packet timing");
    if (packet.sample_description_index > writer_->tracks[index].descriptions.size())
      Fail(ContainerErrorCode::InvalidArgument, "Packet references an undeclared sample description");
    if (packet.discard_padding && packet.discard_padding->ticks && !writer_->SupportsPacketTrim())
      Fail(ContainerErrorCode::Unsupported, "Output format cannot retain packet discard padding");
    if (packet.matroska && !writer_->SupportsMatroskaPacketAttributes())
      Fail(ContainerErrorCode::Unsupported, "Output format cannot retain Matroska packet attributes");
    return writer_->Write(index, packet);
  });
  if (!result.Succeeded() && result.Error().code == ContainerErrorCode::Io) Close();
  return result;
}

ContainerResult<void> MediaMuxer::EndTrack(std::uint32_t track_id, std::optional<std::uint64_t> priming,
                                           std::optional<std::uint64_t> padding) {
  bool sealed = false;
  auto result = ContainerCall<void>([&] {
    if (!writer_) Fail(ContainerErrorCode::InvalidState, "Container output session is closed");
    const auto index = PacketTrack(writer_->tracks, track_id);
    if (writer_->ended[index]) Fail(ContainerErrorCode::InvalidState, "Container output track has ended");
    auto& track = writer_->tracks[index];
    if ((priming || padding) && track.kind != TrackKind::Audio)
      Fail(ContainerErrorCode::InvalidArgument, "Audio trim requires an audio track");
    if (!writer_->SupportsTrim() &&
        ((priming.value_or(0) && priming != track.priming_samples) ||
         (padding.value_or(0) && padding != track.padding_samples)))
      Fail(ContainerErrorCode::Unsupported, "The output layout cannot store audio trim");
    if ((priming && track.priming_samples && priming != track.priming_samples) ||
        (padding && track.padding_samples && padding != track.padding_samples))
      Fail(ContainerErrorCode::InvalidArgument, "Final audio trim conflicts with the track description");
    if (priming) track.priming_samples = priming;
    if (padding) track.padding_samples = padding;
    writer_->ended[index] = sealed = true;
    writer_->TrackEnded(index);
  });
  if (sealed && !result.Succeeded()) Close();
  return result;
}

ContainerResult<void> MediaMuxer::Finish() {
  return ContainerCall<void>([&] {
    auto writer = std::move(writer_);
    if (!writer) Fail(ContainerErrorCode::InvalidState, "Container output session is closed");
    writer->Finish();
    writer->output.Close();
  });
}

void MediaMuxer::Close() noexcept { writer_.reset(); }
} // namespace huxerui::media
