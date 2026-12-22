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

#include <codec/state.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>

static constexpr uint8_t UNTOUCHED = 0x5A;

// A planar picture of one color
static std::vector<uint8_t> make_yuv(const MJpegPitch pitch[4], uint8_t y, uint8_t u, uint8_t v) {
    std::vector<uint8_t> yuv;
    for (const auto &[plane, value] : { std::pair{ 0, y }, std::pair{ 1, u }, std::pair{ 2, v } })
        yuv.insert(yuv.end(), pitch[plane].x * pitch[plane].y, value);
    return yuv;
}

static std::array<int, 3> convert_to_rgb(DecoderColorSpace color_space, bool is_bgra, bool full_range, uint8_t y, uint8_t u, uint8_t v) {
    MJpegPitch pitch[4];
    calculate_pitch_info(64, 64, 0, color_space, false, pitch);
    const std::vector<uint8_t> yuv = make_yuv(pitch, y, u, v);
    std::vector<uint8_t> rgba(64 * 64 * 4, UNTOUCHED);
    EXPECT_TRUE(convert_yuv_to_rgb(yuv.data(), rgba.data(), 64, color_space, is_bgra, full_range, pitch));
    const size_t middle = (32 * 64 + 32) * 4;
    EXPECT_EQ(rgba[middle + 3], 255);
    return { rgba[middle], rgba[middle + 1], rgba[middle + 2] };
}

static void expect_color(const std::array<int, 3> &color, const std::array<int, 3> &expected) {
    for (int i = 0; i < 3; i++)
        EXPECT_NEAR(color[i], expected[i], 2) << "byte " << i;
}

TEST(Mjpeg, ConvertsTheFullRangeOfAByte) {
    for (const auto color_space : { COLORSPACE_YUV444P, COLORSPACE_YUV422P, COLORSPACE_YUV420P }) {
        SCOPED_TRACE(color_space);
        for (const int luma : { 0, 8, 128, 245, 255 })
            expect_color(convert_to_rgb(color_space, false, true, static_cast<uint8_t>(luma), 128, 128), { luma, luma, luma });
        expect_color(convert_to_rgb(color_space, false, true, 76, 85, 255), { 255, 0, 0 });
        expect_color(convert_to_rgb(color_space, true, true, 76, 85, 255), { 0, 0, 255 });
    }
}

TEST(Mjpeg, ConvertsTheRangeOfBt601) {
    for (const auto color_space : { COLORSPACE_YUV444P, COLORSPACE_YUV422P, COLORSPACE_YUV420P }) {
        SCOPED_TRACE(color_space);
        expect_color(convert_to_rgb(color_space, false, false, 16, 128, 128), { 0, 0, 0 });
        expect_color(convert_to_rgb(color_space, false, false, 235, 128, 128), { 255, 255, 255 });
    }
}

TEST(Mjpeg, RefusesColorSpacesItCannotConvert) {
    const MJpegPitch pitch[4]{ { 64, 64 } };
    const std::vector<uint8_t> yuv(64 * 64);
    std::vector<uint8_t> rgba(64 * 64 * 4);
    EXPECT_FALSE(convert_yuv_to_rgb(yuv.data(), rgba.data(), 64, COLORSPACE_GRAYSCALE, false, true, pitch));
}

static std::vector<uint8_t> encode_jpeg(uint32_t width, uint32_t height, DecoderColorSpace color_space, std::array<uint8_t, 3> rgb) {
    std::vector<uint8_t> rgba;
    for (uint32_t i = 0; i < width * height; i++)
        rgba.insert(rgba.end(), { rgb[0], rgb[1], rgb[2], 255 });
    std::vector<uint8_t> yuv(width * height * 3);
    convert_rgb_to_yuv(rgba.data(), yuv.data(), width, height, color_space, false, static_cast<int32_t>(width));
    std::vector<uint8_t> jpeg(100000);
    const int size = convert_yuv_to_jpeg(yuv.data(), jpeg.data(), width, height, static_cast<uint32_t>(jpeg.size()), color_space, 0);
    EXPECT_GT(size, 0);
    jpeg.resize(std::max(size, 0));
    return jpeg;
}

class MjpegDecoder : public testing::Test {
protected:
    MjpegDecoderState decoder;
    MJpegPitch pitch[4];
    DecoderSize size{};

    void configure(int downscale_ratio) {
        MJpegDecoderOptions options{ true, downscale_ratio };
        decoder.configure(&options);
    }
};

TEST_F(MjpegDecoder, GetsTheColorsOfAnEncodedPictureBack) {
    configure(1);
    for (const auto color_space : { COLORSPACE_YUV422P, COLORSPACE_YUV420P }) {
        SCOPED_TRACE(color_space);
        for (const std::array<uint8_t, 3> color : { std::array<uint8_t, 3>{ 0, 0, 0 }, { 255, 255, 255 }, { 200, 30, 60 } }) {
            const std::vector<uint8_t> jpeg = encode_jpeg(64, 64, color_space, color);
            std::vector<uint8_t> yuv(64 * 64 * 3);
            ASSERT_TRUE(decoder.send(jpeg.data(), static_cast<uint32_t>(jpeg.size())));
            ASSERT_EQ(decoder.receive(yuv.data(), static_cast<uint32_t>(yuv.size()), &size), MjpegResult::Picture);
            EXPECT_EQ(decoder.get_color_space(), color_space);
            decoder.get_pitch_info(pitch);
            std::vector<uint8_t> rgba(64 * 64 * 4);
            ASSERT_TRUE(convert_yuv_to_rgb(yuv.data(), rgba.data(), 64, color_space, false, true, pitch));
            for (int i = 0; i < 3; i++)
                EXPECT_NEAR(rgba[(32 * 64 + 32) * 4 + i], color[i], 4) << "byte " << i;
        }
    }
}

TEST_F(MjpegDecoder, WritesNothingToASmallBuffer) {
    const std::vector<uint8_t> jpeg = encode_jpeg(80, 64, COLORSPACE_YUV420P, { 1, 2, 3 });
    for (const int downscale_ratio : { 1, 2 }) {
        SCOPED_TRACE(downscale_ratio);
        configure(downscale_ratio);
        ASSERT_TRUE(decoder.send(jpeg.data(), static_cast<uint32_t>(jpeg.size())));
        ASSERT_EQ(decoder.receive(nullptr, 0, &size), MjpegResult::Picture);
        EXPECT_EQ(size.width, 80u);
        EXPECT_EQ(size.height, 64u);
        decoder.get_pitch_info(pitch);
        const uint32_t needed = pitch[0].x * pitch[0].y + 2 * pitch[1].x * pitch[1].y;

        std::vector<uint8_t> yuv(needed, UNTOUCHED);
        ASSERT_TRUE(decoder.send(jpeg.data(), static_cast<uint32_t>(jpeg.size())));
        EXPECT_EQ(decoder.receive(yuv.data(), needed - 1, &size), MjpegResult::BufferTooSmall);
        EXPECT_TRUE(std::all_of(yuv.begin(), yuv.end(), [](uint8_t byte) { return byte == UNTOUCHED; }));

        ASSERT_TRUE(decoder.send(jpeg.data(), static_cast<uint32_t>(jpeg.size())));
        EXPECT_EQ(decoder.receive(yuv.data(), needed, &size), MjpegResult::Picture);
    }
}

TEST_F(MjpegDecoder, TellsDataThatIsNoPicture) {
    configure(1);
    decoder.get_pitch_info(pitch);
    EXPECT_EQ(pitch[0].x, 0u);
    std::vector<uint8_t> yuv(64 * 64 * 3);
    const std::vector<uint8_t> garbage(1000, '?');
    EXPECT_FALSE(decoder.send(garbage.data(), static_cast<uint32_t>(garbage.size()))
        && decoder.receive(yuv.data(), static_cast<uint32_t>(yuv.size()), &size) == MjpegResult::Picture);

    // The next picture isn't affected
    const std::vector<uint8_t> jpeg = encode_jpeg(64, 64, COLORSPACE_YUV420P, { 1, 2, 3 });
    ASSERT_TRUE(decoder.send(jpeg.data(), static_cast<uint32_t>(jpeg.size())));
    EXPECT_EQ(decoder.receive(yuv.data(), static_cast<uint32_t>(yuv.size()), &size), MjpegResult::Picture);
}

TEST_F(MjpegDecoder, TakesAPictureOfOnePixel) {
    configure(1);
    const std::array<uint8_t, 3> pixel{ 200, 100, 150 };
    std::vector<uint8_t> jpeg(100000);
    const int jpeg_size = convert_yuv_to_jpeg(pixel.data(), jpeg.data(), 1, 1, static_cast<uint32_t>(jpeg.size()), COLORSPACE_YUV420P, 0);
    ASSERT_GT(jpeg_size, 0);
    jpeg.resize(jpeg_size);
    std::vector<uint8_t> yuv(16 * 16 * 3);
    ASSERT_TRUE(decoder.send(jpeg.data(), static_cast<uint32_t>(jpeg.size())));
    ASSERT_EQ(decoder.receive(yuv.data(), static_cast<uint32_t>(yuv.size()), &size), MjpegResult::Picture);
    decoder.get_pitch_info(pitch);
    const uint8_t *u = &yuv[pitch[0].x * pitch[0].y];
    const uint8_t *v = u + pitch[1].x * pitch[1].y;
    // The pixel fills the picture
    for (const uint32_t i : { 0u, pitch[0].x * pitch[0].y - 1 })
        EXPECT_NEAR(yuv[i], pixel[0], 2);
    for (const uint32_t i : { 0u, pitch[1].x * pitch[1].y - 1 }) {
        EXPECT_NEAR(u[i], pixel[1], 2);
        EXPECT_NEAR(v[i], pixel[2], 2);
    }
}
