// Copyright 2025 Google LLC. All rights reserved.
//
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file or at
// https://developers.google.com/open-source/licenses/bsd

#include <packager/media/formats/mp4/mp4_muxer.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <packager/file.h>
#include <packager/media/base/audio_stream_info.h>
#include <packager/media/base/fourccs.h>
#include <packager/media/base/media_handler_test_base.h>
#include <packager/media/base/media_sample.h>
#include <packager/media/base/muxer_options.h>
#include <packager/media/base/stream_info.h>
#include <packager/media/formats/mp4/box_definitions.h>
#include <packager/media/formats/mp4/box_reader.h>
#include <packager/status.h>

namespace shaka {
namespace media {
namespace mp4 {

// Unit tests for MP4Muxer's EditList offset computation
// (UpdateEditListOffsetFromSample), which decides the EditList media_time and,
// via the fragmenter, the baseMediaDecodeTime bias for the first sample.
class MP4MuxerTest : public ::testing::Test {
 protected:
  // Runs UpdateEditListOffsetFromSample on a first sample with the given
  // pts/dts and returns its status. On success |offset| receives the resulting
  // edit_list_offset_.
  Status ComputeEditListOffset(int64_t pts, int64_t dts, int64_t* offset) {
    MuxerOptions options;
    MP4Muxer muxer(options);
    const uint8_t kData[] = {0x00};
    auto sample =
        MediaSample::CopyFrom(kData, sizeof(kData), /*is_key_frame=*/true);
    sample->set_pts(pts);
    sample->set_dts(dts);
    Status status = muxer.UpdateEditListOffsetFromSample(*sample);
    if (status.ok() && offset)
      *offset = muxer.edit_list_offset_.value();
    return status;
  }

  int64_t EditListOffset(int64_t pts, int64_t dts) {
    int64_t offset = -1;
    EXPECT_TRUE(ComputeEditListOffset(pts, dts, &offset).ok());
    return offset;
  }

  // Returns the roll distance signalled for a 48 kHz audio stream with the
  // given preroll, whose first sample has the given duration.
  int16_t RollDistance(Codec codec,
                       int32_t time_scale,
                       int64_t sample_duration,
                       uint64_t seek_preroll_ns) {
    const AudioStreamInfo stream_info(
        /*track_id=*/1, time_scale, /*duration=*/0, codec, "codec",
        /*codec_config=*/nullptr, /*codec_config_size=*/0, /*sample_bits=*/16,
        /*num_channels=*/2, /*sampling_frequency=*/48000, seek_preroll_ns,
        /*codec_delay_ns=*/0, /*max_bitrate=*/0, /*avg_bitrate=*/0, "eng",
        /*is_encrypted=*/false);
    MuxerOptions options;
    MP4Muxer muxer(options);
    muxer.first_sample_duration_ = sample_duration;
    Track track;
    EXPECT_TRUE(muxer.GenerateAudioTrak(&stream_info, &track));
    const auto& descriptions =
        track.media.information.sample_table.sample_group_descriptions;
    EXPECT_EQ(1u, descriptions.size());
    EXPECT_EQ(FOURCC_roll, descriptions[0].grouping_type);
    EXPECT_EQ(1u, descriptions[0].audio_roll_recovery_entries.size());
    return descriptions[0].audio_roll_recovery_entries[0].roll_distance;
  }

  // Returns the first |T| box in |file_name|.
  template <typename T>
  T ReadBoxFromFile(const std::string& file_name) {
    std::string data;
    EXPECT_TRUE(File::ReadFileToString(file_name.c_str(), &data));
    T box;
    const uint8_t* buffer = reinterpret_cast<const uint8_t*>(data.data());
    size_t size = data.size();
    bool err = false;
    while (std::unique_ptr<BoxReader> reader{
        BoxReader::ReadBox(buffer, size, &err)}) {
      if (reader->type() == box.BoxType()) {
        EXPECT_TRUE(box.Parse(reader.get()));
        return box;
      }
      buffer += reader->size();
      size -= reader->size();
    }
    ADD_FAILURE() << "Missing box in " << file_name;
    return box;
  }

  // Muxes packets with the given durations, in PCM samples at 48 kHz, into
  // segments with |packets_per_segment| packets. Returns the roll distance that
  // is signalled for every packet. The preroll is 80 ms.
  std::vector<int16_t> MuxPackets(Codec codec,
                                  const std::vector<int64_t>& durations,
                                  size_t packets_per_segment) {
    const size_t kStreamIndex = 0;
    // AAC-LC, 48 kHz, stereo.
    const std::vector<uint8_t> codec_config =
        codec == kCodecAAC ? std::vector<uint8_t>{0x11, 0x90}
                           : std::vector<uint8_t>();
    MuxerOptions options;
    options.output_file_name = "memory://roll/init.mp4";
    options.segment_template = "memory://roll/$Number$.m4s";
    auto input = std::make_shared<FakeInputMediaHandler>();
    EXPECT_TRUE(input->AddHandler(std::make_shared<MP4Muxer>(options)).ok());
    EXPECT_TRUE(input->Initialize().ok());
    EXPECT_TRUE(
        input
            ->Dispatch(StreamData::FromStreamInfo(
                kStreamIndex,
                std::make_shared<AudioStreamInfo>(
                    /*track_id=*/1, /*time_scale=*/48000, /*duration=*/0, codec,
                    "codec", codec_config.data(), codec_config.size(),
                    /*sample_bits=*/16,
                    /*num_channels=*/2, /*sampling_frequency=*/48000,
                    /*seek_preroll_ns=*/80000000, /*codec_delay_ns=*/0,
                    /*max_bitrate=*/0, /*avg_bitrate=*/0, "eng",
                    /*is_encrypted=*/false)))
            .ok());

    int64_t timestamp = 0;
    int64_t num_segments = 0;
    auto segment_info = std::make_shared<SegmentInfo>();
    for (size_t i = 0; i < durations.size(); ++i) {
      const uint8_t kData[] = {0x00};
      auto sample =
          MediaSample::CopyFrom(kData, sizeof(kData), /*is_key_frame=*/true);
      sample->set_pts(timestamp);
      sample->set_dts(timestamp);
      sample->set_duration(durations[i]);
      timestamp += durations[i];
      EXPECT_TRUE(
          input->Dispatch(StreamData::FromMediaSample(kStreamIndex, sample))
              .ok());
      if ((i + 1) % packets_per_segment != 0 && i + 1 != durations.size())
        continue;
      segment_info->duration = timestamp - segment_info->start_timestamp;
      segment_info->segment_number = ++num_segments;
      EXPECT_TRUE(input
                      ->Dispatch(StreamData::FromSegmentInfo(kStreamIndex,
                                                             segment_info))
                      .ok());
      segment_info = std::make_shared<SegmentInfo>();
      segment_info->start_timestamp = timestamp;
    }
    EXPECT_TRUE(input->FlushAllDownstreams().ok());

    const Movie moov = ReadBoxFromFile<Movie>(options.output_file_name);
    const auto& track_entries =
        moov.tracks[0]
            .media.information.sample_table.sample_group_descriptions[0]
            .audio_roll_recovery_entries;
    std::vector<int16_t> roll_distances;
    for (int64_t number = 1; number <= num_segments; ++number) {
      const TrackFragment traf =
          ReadBoxFromFile<MovieFragment>("memory://roll/" +
                                         std::to_string(number) + ".m4s")
              .tracks[0];
      EXPECT_EQ(1u, traf.sample_to_groups.size());
      EXPECT_EQ(FOURCC_roll, traf.sample_to_groups[0].grouping_type);
      for (const auto& entry : traf.sample_to_groups[0].entries) {
        const uint32_t kFragmentBase =
            SampleToGroupEntry::kTrackFragmentGroupDescriptionIndexBase;
        const uint32_t index = entry.group_description_index;
        const int16_t roll_distance =
            index > kFragmentBase
                ? traf.sample_group_descriptions.at(0)
                      .audio_roll_recovery_entries.at(index - kFragmentBase - 1)
                      .roll_distance
                : track_entries.at(index - 1).roll_distance;
        roll_distances.insert(roll_distances.end(), entry.sample_count,
                              roll_distance);
      }
    }
    return roll_distances;
  }
};

TEST_F(MP4MuxerTest, NoOffsetNonNegativePtsNeedsNoEditList) {
  // pts == dts >= 0: nothing to shift.
  EXPECT_EQ(0, EditListOffset(/*pts=*/1000, /*dts=*/1000));
}

TEST_F(MP4MuxerTest, NegativePtsNoOffset) {
  // pts == dts < 0 (e.g. audio priming): shift so decode time becomes 0.
  EXPECT_EQ(500, EditListOffset(/*pts=*/-500, /*dts=*/-500));
}

TEST_F(MP4MuxerTest, BFramesNonNegativePts) {
  // pts > dts with pts >= 0 (reordering / B-frames): offset is pts - dts, which
  // makes the decode time equal to pts (non-negative).
  EXPECT_EQ(300, EditListOffset(/*pts=*/300, /*dts=*/0));
}

TEST_F(MP4MuxerTest, BFramesNegativePts) {
  // Regression test for
  // https://github.com/shaka-project/shaka-packager/issues/1265.
  // pts > dts but pts < 0. Using pts - dts (=1471) would make the
  // baseMediaDecodeTime negative (decode_time = first_dts + offset = pts). The
  // offset must instead be -dts so the decode time is exactly 0.
  EXPECT_EQ(1600, EditListOffset(/*pts=*/-129, /*dts=*/-1600));
}

TEST_F(MP4MuxerTest, PtsLessThanDtsFails) {
  int64_t offset = -1;
  EXPECT_FALSE(ComputeEditListOffset(/*pts=*/100, /*dts=*/200, &offset).ok());
}

TEST_F(MP4MuxerTest, RollDistanceIsInUnitsOfSamples) {
  const uint64_t kPrerollNs = 80000000;
  EXPECT_EQ(-4, RollDistance(kCodecAAC, 48000, 1024, kPrerollNs));
  EXPECT_EQ(-2, RollDistance(kCodecAAC, 48000, 2048, kPrerollNs));
  // The time scale may be different from the sampling frequency.
  EXPECT_EQ(-4, RollDistance(kCodecAAC, 1000000, 21333, kPrerollNs));
}

TEST_F(MP4MuxerTest, RollDistanceCoversOpusPreroll) {
  const uint64_t kPrerollNs = 80000000;
  // An Opus packet has 1 to 48 frames of 2.5 ms, i.e. it is up to 120 ms.
  for (int frames = 1; frames <= 48; ++frames) {
    SCOPED_TRACE(frames);
    // 80 ms is 32 frames.
    const int expected = -((32 + frames - 1) / frames);
    EXPECT_EQ(expected,
              RollDistance(kCodecOpus, 48000, 120 * frames, kPrerollNs));
    // Durations from WebM can be off by 1 ms.
    for (int error_us : {-1000, 0, 1000}) {
      EXPECT_EQ(expected, RollDistance(kCodecOpus, 1000000,
                                       2500 * frames + error_us, kPrerollNs));
    }
  }
}

TEST_F(MP4MuxerTest, RollDistanceFollowsOpusPacketDuration) {
  const int64_t kMs = 48;
  // 20 ms, then 10 ms from the third packet of the second segment.
  std::vector<int64_t> durations(8, 20 * kMs);
  durations.insert(durations.end(), 10, 10 * kMs);
  EXPECT_EQ(std::vector<int16_t>({-4, -4, -4, -4, -4, -4,  //
                                  -4, -4, -4, -5, -5, -6,  //
                                  -6, -7, -7, -8, -8, -8}),
            MuxPackets(kCodecOpus, durations, /*packets_per_segment=*/6));
}

TEST_F(MP4MuxerTest, RollDistanceWithMissingOpusPackets) {
  const int64_t kMs = 48;
  // The duration of a packet includes the gap after it.
  std::vector<int64_t> durations(8, 20 * kMs);
  durations[0] = 60 * kMs;
  EXPECT_EQ(std::vector<int16_t>({-2, -2, -2, -3, -4, -4, -4, -4}),
            MuxPackets(kCodecOpus, durations, /*packets_per_segment=*/8));

  durations.assign(8, 20 * kMs);
  durations[4] = 100 * kMs;
  EXPECT_EQ(std::vector<int16_t>(8, -4),
            MuxPackets(kCodecOpus, durations, /*packets_per_segment=*/8));
}

TEST_F(MP4MuxerTest, RollDistanceOfAacDoesNotFollowDuration) {
  std::vector<int64_t> durations(4, 1024);
  durations.insert(durations.end(), 8, 512);
  EXPECT_EQ(std::vector<int16_t>(12, -4),
            MuxPackets(kCodecAAC, durations, /*packets_per_segment=*/6));
}

TEST_F(MP4MuxerTest, RollDistanceWithUnknownSampleDuration) {
  const uint64_t kPrerollNs = 80000000;
  EXPECT_EQ(-1, RollDistance(kCodecAAC, 48000, 0, kPrerollNs));
  EXPECT_EQ(-1, RollDistance(kCodecAAC, 48000, -1, kPrerollNs));
  // The shortest packets need the largest roll distance.
  EXPECT_EQ(-32, RollDistance(kCodecOpus, 48000, 0, kPrerollNs));
}

TEST_F(MP4MuxerTest, RollDistanceIsLimited) {
  const uint64_t kSampleNs = 1000000;
  EXPECT_EQ(-32767, RollDistance(kCodecAAC, 1000, 1, 32767 * kSampleNs));
  EXPECT_EQ(-32767, RollDistance(kCodecAAC, 1000, 1, 40000 * kSampleNs));
}

}  // namespace mp4
}  // namespace media
}  // namespace shaka
