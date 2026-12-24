// Copyright 2025 Google LLC. All rights reserved.
//
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file or at
// https://developers.google.com/open-source/licenses/bsd

#include <packager/media/formats/mp4/mp4_muxer.h>

#include <cstdint>

#include <gtest/gtest.h>

#include <packager/media/base/audio_stream_info.h>
#include <packager/media/base/fourccs.h>
#include <packager/media/base/media_sample.h>
#include <packager/media/base/muxer_options.h>
#include <packager/media/base/stream_info.h>
#include <packager/media/formats/mp4/box_definitions.h>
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
