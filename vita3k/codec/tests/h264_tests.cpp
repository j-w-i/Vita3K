// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include "bit_writer.h"

#include <codec/state.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>

struct Yuv {
    uint8_t y, u, v;
};

static void add_nal(std::vector<uint8_t> &stream, uint8_t header, BitWriter &bits) {
    // The stop bit, also when the data ends with a whole byte
    bits.put(1, 1);
    bits.align();
    stream.insert(stream.end(), { 0, 0, 0, 1, header });
    int zeros = 0;
    for (const uint8_t byte : bits.data) {
        if (zeros == 2 && byte <= 3) {
            stream.push_back(3);
            zeros = 0;
        }
        stream.push_back(byte);
        zeros = byte == 0 ? zeros + 1 : 0;
    }
}

// A stream of one picture that stores its pixels as they are. Each macroblock has one color.
static std::vector<uint8_t> make_picture(int mb_width, int mb_height, const std::vector<Yuv> &colors) {
    std::vector<uint8_t> stream;

    BitWriter sps;
    sps.put(66, 8); // Baseline profile
    sps.put(0, 8);
    sps.put(10, 8); // Level
    sps.put_ue(0); // seq_parameter_set_id
    sps.put_ue(0); // log2_max_frame_num_minus4
    sps.put_ue(2); // pic_order_cnt_type
    sps.put_ue(1); // max_num_ref_frames
    sps.put(0, 1);
    sps.put_ue(mb_width - 1);
    sps.put_ue(mb_height - 1);
    sps.put(1, 1); // frame_mbs_only_flag
    sps.put(1, 1); // direct_8x8_inference_flag
    sps.put(0, 2); // No cropping, no VUI
    add_nal(stream, 0x67, sps);

    BitWriter pps;
    pps.put_ue(0); // pic_parameter_set_id
    pps.put_ue(0); // seq_parameter_set_id
    pps.put(0, 2); // CAVLC
    pps.put_ue(0); // num_slice_groups_minus1
    pps.put_ue(0);
    pps.put_ue(0);
    pps.put(0, 3); // No weighted prediction
    pps.put_ue(0); // pic_init_qp_minus26
    pps.put_ue(0);
    pps.put_ue(0);
    pps.put(1, 1); // deblocking_filter_control_present_flag
    pps.put(0, 2);
    add_nal(stream, 0x68, pps);

    BitWriter slice;
    slice.put_ue(0); // first_mb_in_slice
    slice.put_ue(7); // I slice
    slice.put_ue(0); // pic_parameter_set_id
    slice.put(0, 4); // frame_num
    slice.put_ue(0); // idr_pic_id
    slice.put(0, 2); // dec_ref_pic_marking
    slice.put_ue(0); // slice_qp_delta
    slice.put_ue(1); // disable_deblocking_filter_idc
    for (const Yuv &color : colors) {
        slice.put_ue(25); // I_PCM
        slice.align();
        for (int i = 0; i < 256; i++)
            slice.put(color.y, 8);
        for (int i = 0; i < 64; i++)
            slice.put(color.u, 8);
        for (int i = 0; i < 64; i++)
            slice.put(color.v, 8);
    }
    add_nal(stream, 0x65, slice);
    return stream;
}

using Pixel = std::array<uint8_t, 4>;

class H264Rgb : public testing::Test {
protected:
    static constexpr uint8_t UNTOUCHED = 0x5A;
    static constexpr int WIDTH = 32;
    static constexpr int HEIGHT = 16;
    static constexpr int PITCH = 48;

    std::vector<uint8_t> picture_data = std::vector<uint8_t>((PITCH * HEIGHT + 64) * 4, UNTOUCHED);

    // Decodes a picture of two macroblocks
    void decode(H264PixelFormat format, H264ColorMatrix matrix, uint8_t alpha, Yuv left, Yuv right, int width = WIDTH, int height = HEIGHT) {
        H264DecoderState decoder(WIDTH, HEIGHT);
        ASSERT_TRUE(decoder.initialized());
        const std::vector<uint8_t> stream = make_picture(2, 1, { left, right });
        const H264Output output{ picture_data.data(), width, height, PITCH, format, matrix, alpha };
        H264Picture picture{};
        H264Result result = decoder.decode(stream.data(), static_cast<int>(stream.size()), 1234, UINT64_MAX, output, picture);
        if (result == H264Result::NoPicture)
            result = decoder.stop(output, picture);
        ASSERT_EQ(result, H264Result::Picture);
        EXPECT_EQ(picture.width, static_cast<uint32_t>(WIDTH));
        EXPECT_EQ(picture.height, static_cast<uint32_t>(HEIGHT));
        EXPECT_EQ(picture.pts, 1234u);
    }
    void expect_pixel(int x, int y, Pixel expected) const {
        for (int i = 0; i < 4; i++)
            EXPECT_NEAR(picture_data[(y * PITCH + x) * 4 + i], expected[i], 2) << "byte " << i << " of " << x << ", " << y;
    }
};

TEST_F(H264Rgb, WritesRgbaPixels) {
    // Black and red in the range of a video
    decode(H264PixelFormat::RGBA, H264ColorMatrix::BT601, 255, { 16, 128, 128 }, { 81, 90, 240 });
    expect_pixel(0, 0, { 0, 0, 0, 255 });
    expect_pixel(14, 15, { 0, 0, 0, 255 });
    expect_pixel(18, 0, { 255, 0, 0, 255 });
    expect_pixel(31, 15, { 255, 0, 0, 255 });
    // The padding of the rows and what is past the picture stay
    for (int y = 0; y < HEIGHT; y++) {
        const auto row = picture_data.begin() + y * PITCH * 4;
        EXPECT_TRUE(std::all_of(row + WIDTH * 4, row + PITCH * 4, [](uint8_t byte) { return byte == UNTOUCHED; }));
    }
    EXPECT_TRUE(std::all_of(picture_data.begin() + PITCH * HEIGHT * 4, picture_data.end(), [](uint8_t byte) { return byte == UNTOUCHED; }));
}

TEST_F(H264Rgb, WritesBgraPixelsWithTheAlphaAskedFor) {
    decode(H264PixelFormat::BGRA, H264ColorMatrix::Stream, 0x40, { 235, 128, 128 }, { 81, 90, 240 });
    expect_pixel(0, 0, { 255, 255, 255, 0x40 });
    expect_pixel(31, 15, { 0, 0, 255, 0x40 });
}

TEST_F(H264Rgb, UsesTheMatrixAskedFor) {
    // Red with the BT.709 matrix
    decode(H264PixelFormat::RGBA, H264ColorMatrix::BT709, 255, { 16, 128, 128 }, { 63, 102, 240 });
    expect_pixel(0, 0, { 0, 0, 0, 255 });
    expect_pixel(31, 15, { 255, 0, 0, 255 });
    decode(H264PixelFormat::RGBA, H264ColorMatrix::BT601Full, 255, { 16, 128, 128 }, { 76, 85, 255 });
    expect_pixel(0, 0, { 16, 16, 16, 255 });
    expect_pixel(31, 15, { 255, 0, 0, 255 });
    decode(H264PixelFormat::RGBA, H264ColorMatrix::BT709Full, 255, { 235, 128, 128 }, { 54, 99, 255 });
    expect_pixel(0, 0, { 235, 235, 235, 255 });
    expect_pixel(31, 15, { 255, 0, 0, 255 });
}

TEST_F(H264Rgb, ScalesToTheSizeAskedFor) {
    decode(H264PixelFormat::RGBA, H264ColorMatrix::BT601, 255, { 16, 128, 128 }, { 235, 128, 128 }, 16, 8);
    expect_pixel(0, 0, { 0, 0, 0, 255 });
    expect_pixel(15, 7, { 255, 255, 255, 255 });
    EXPECT_EQ(picture_data[16 * 4], UNTOUCHED);
    EXPECT_EQ(picture_data[8 * PITCH * 4], UNTOUCHED);
}

TEST_F(H264Rgb, StillWritesYuvPictures) {
    decode(H264PixelFormat::NV12, H264ColorMatrix::Stream, 0, { 16, 100, 150 }, { 235, 110, 160 });
    EXPECT_EQ(picture_data[0], 16);
    EXPECT_EQ(picture_data[31], 235);
    EXPECT_EQ(picture_data[PITCH * HEIGHT], 100);
    EXPECT_EQ(picture_data[PITCH * HEIGHT + 1], 150);
    decode(H264PixelFormat::YUV420P, H264ColorMatrix::Stream, 0, { 16, 100, 150 }, { 235, 110, 160 });
    EXPECT_EQ(picture_data[PITCH * HEIGHT + 1], 100);
    EXPECT_EQ(picture_data[PITCH * HEIGHT + PITCH / 2 * HEIGHT / 2 + 8], 160);
}
