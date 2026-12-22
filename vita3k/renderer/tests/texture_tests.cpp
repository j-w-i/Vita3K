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

#include <renderer/functions.h>
#include <renderer/gl/functions.h>
#include <renderer/texture_cache.h>
#include <renderer/types.h>
#include <renderer/vulkan/gxm_to_vulkan.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>
#include <util/align.h>
#include <util/float_to_half.h>

#include <gtest/gtest.h>

// the renderer has it in a file the tests do not need
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

using namespace renderer;

namespace {

struct Upload {
    SceGxmTextureBaseFormat format;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    std::vector<uint8_t> pixels;

    template <typename T>
    T at(uint32_t x, uint32_t y) const {
        T value;
        std::memcpy(&value, pixels.data() + (y * stride + x) * sizeof(T), sizeof(T));
        return value;
    }
};

// Keeps what would be given to the GPU
class RecordingTextureCache : public TextureCache {
public:
    std::vector<Upload> uploads;

    void select(size_t index, const SceGxmTexture &texture) override {}
    void configure_texture(const SceGxmTexture &texture) override {}
    void import_configure_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, bool is_srgb, uint16_t nb_components, uint16_t mipcount, bool swap_rb) override {}
    void upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, uint32_t mip_index, const void *pixels, int face, uint32_t pixels_per_stride) override {
        const auto *bytes = static_cast<const uint8_t *>(pixels);
        const size_t size = pixels_per_stride * height * gxm::bits_per_pixel(base_format) / 8;
        uploads.push_back({ base_format, width, height, pixels_per_stride, { bytes, bytes + size } });
    }
};

struct TextureUploadTest : testing::Test {
    MemState mem;
    Address block = 0;
    RecordingTextureCache cache;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        block = alloc(mem, 0x100000, "texture");
        ASSERT_NE(block, 0);
        cache.backend = Backend::Vulkan;
    }

    template <typename T>
    T *guest() {
        return Ptr<T>(block).get(mem);
    }

    SceGxmTexture texture(SceGxmTextureFormat format, SceGxmTextureType type, uint32_t width, uint32_t height, uint32_t mip_count = 1) const {
        SceGxmTexture result{};
        if (type == SCE_GXM_TEXTURE_SWIZZLED || type == SCE_GXM_TEXTURE_CUBE) {
            result.width_base2 = std::bit_width(width) - 1;
            result.height_base2 = std::bit_width(height) - 1;
        } else {
            result.width = width - 1;
            result.height = height - 1;
        }
        result.base_format = (format >> 24) & 0x1F;
        result.format0 = format >> 31;
        result.swizzle_format = (format >> 12) & 7;
        result.type = type >> 29;
        // 0xF stands for a texture without a mip chain
        result.mip_count = (mip_count - 1) & 0xF;
        result.data_addr = block >> 2;
        result.normalize_mode = 1;
        return result;
    }

    const Upload &upload(const SceGxmTexture &gxm_texture) {
        cache.uploads.clear();
        cache.upload_texture(gxm_texture, mem);
        EXPECT_FALSE(cache.uploads.empty());
        return cache.uploads.front();
    }

    void for_both_backends(const std::function<void()> &check) {
        for (const Backend backend : { Backend::Vulkan, Backend::OpenGL }) {
            SCOPED_TRACE(backend == Backend::Vulkan ? "Vulkan" : "OpenGL");
            cache.backend = backend;
            check();
        }
    }
};

using Half4 = std::array<uint16_t, 4>;

std::array<float, 4> decode(const Half4 &texel) {
    return { util::decode_flt16(texel[0]), util::decode_flt16(texel[1]), util::decode_flt16(texel[2]), util::decode_flt16(texel[3]) };
}

void expect_texel(const Half4 &texel, const std::array<float, 4> &expected) {
    const auto value = decode(texel);
    for (int i = 0; i < 4; i++)
        EXPECT_NEAR(value[i], expected[i], 0.0005f) << "component " << i;
}

// place of a texel in a texture of each type, for sizes that are powers of two of at least 32
uint32_t texel_offset(SceGxmTextureType type, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    switch (type) {
    case SCE_GXM_TEXTURE_SWIZZLED:
        return renderer::texture::encode_morton(x, y, width, height);
    case SCE_GXM_TEXTURE_TILED:
        return ((y / 32) * (width / 32) + x / 32) * 1024 + (y % 32) * 32 + x % 32;
    default:
        return y * width + x;
    }
}

constexpr std::array layouts = { SCE_GXM_TEXTURE_LINEAR, SCE_GXM_TEXTURE_TILED, SCE_GXM_TEXTURE_SWIZZLED };

} // namespace

TEST_F(TextureUploadTest, u8u3u3u2_in_every_layout) {
    for (const SceGxmTextureType type : layouts) {
        SCOPED_TRACE(type);
        for (uint32_t i = 0; i < 64 * 32; i++)
            guest<uint16_t>()[i] = 0;
        // alpha 0x80, red 7, green 0, blue 3
        guest<uint16_t>()[texel_offset(type, 41, 9, 64, 32)] = 0x80E3;
        const Upload &result = upload(texture(SCE_GXM_TEXTURE_FORMAT_U8U3U3U2_ARGB, type, 64, 32));
        EXPECT_EQ(result.format, SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8);
        EXPECT_EQ(result.at<uint32_t>(41, 9), 0x80FF00FF);
        EXPECT_EQ(result.at<uint32_t>(9, 41 % 32), 0);
    }
}

TEST_F(TextureUploadTest, u2f10f10f10_in_every_layout) {
    for_both_backends([&] {
        for (const SceGxmTextureType type : layouts) {
            SCOPED_TRACE(type);
            for (uint32_t i = 0; i < 64 * 32; i++)
                guest<uint32_t>()[i] = 0;
            // alpha 1, blue 0.5, green 2, red 1
            guest<uint32_t>()[texel_offset(type, 41, 9, 64, 32)] = (3u << 30) | (0x1C0 << 20) | (0x200 << 10) | 0x1E0;
            const Upload &result = upload(texture(SCE_GXM_TEXTURE_FORMAT_U2F10F10F10_ABGR, type, 64, 32));
            EXPECT_EQ(result.format, SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16);
            expect_texel(result.at<Half4>(41, 9), { 1.f, 2.f, 0.5f, 1.f });
            expect_texel(result.at<Half4>(0, 0), { 0.f, 0.f, 0.f, 0.f });
        }
    });
}

TEST_F(TextureUploadTest, s5s5u6_keeps_the_signs) {
    for_both_backends([&] {
        for (const SceGxmTextureType type : layouts) {
            SCOPED_TRACE(type);
            const uint32_t place = texel_offset(type, 41, 9, 64, 32);
            // red -1, green 15 / 15, blue 63 / 63
            guest<uint16_t>()[place] = (0x3F << 10) | (0x0F << 5) | 0x11;
            const Upload &bgr = upload(texture(SCE_GXM_TEXTURE_FORMAT_U6S5S5_BGR, type, 64, 32));
            EXPECT_EQ(bgr.format, SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16);
            expect_texel(bgr.at<Half4>(41, 9), { -1.f, 1.f, 1.f, 1.f });

            // red 5 / 15, green -5 / 15, blue 21 / 63, the lowest bits come first
            guest<uint16_t>()[place] = (0x05 << 11) | (0x1B << 6) | 0x15;
            const Upload &rgb = upload(texture(SCE_GXM_TEXTURE_FORMAT_S5S5U6_RGB, type, 64, 32));
            expect_texel(rgb.at<Half4>(41, 9), { 1.f / 3, -1.f / 3, 1.f / 3, 1.f });
        }
    });
}

TEST_F(TextureUploadTest, x8s8s8u8_keeps_the_signs) {
    for_both_backends([&] {
        for (const SceGxmTextureType type : layouts) {
            SCOPED_TRACE(type);
            const uint32_t place = texel_offset(type, 41, 9, 64, 32);
            guest<uint32_t>()[place] = 0x12817FFF;
            const Upload &bgr = upload(texture(SCE_GXM_TEXTURE_FORMAT_X8S8S8U8_1BGR, type, 64, 32));
            EXPECT_EQ(bgr.format, SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16);
            expect_texel(bgr.at<Half4>(41, 9), { 1.f, 1.f, -1.f, 1.f });

            const Upload &rgb = upload(texture(SCE_GXM_TEXTURE_FORMAT_X8U8S8S8_1RGB, type, 64, 32));
            expect_texel(rgb.at<Half4>(41, 9), { -1.f / 127, 1.f, 0x81 / 255.f, 1.f });
        }
    });
}

TEST_F(TextureUploadTest, vulkan_gives_the_depth_as_a_float) {
    for (const SceGxmTextureType type : layouts) {
        SCOPED_TRACE(type);
        guest<uint32_t>()[texel_offset(type, 41, 9, 64, 32)] = 0x55FFFFFF;
        const Upload &lower = upload(texture(SCE_GXM_TEXTURE_FORMAT_X8U24_SD, type, 64, 32));
        EXPECT_EQ(lower.format, SCE_GXM_TEXTURE_BASE_FORMAT_F32);
        EXPECT_EQ(lower.at<float>(41, 9), 1.f);
        guest<uint32_t>()[texel_offset(type, 41, 9, 64, 32)] = 0x00000155;
        const Upload &upper = upload(texture(SCE_GXM_TEXTURE_FORMAT_U24X8_DS, type, 64, 32));
        EXPECT_EQ(upper.at<float>(41, 9), 1.f / 0xFFFFFF);
    }
}

TEST_F(TextureUploadTest, shared_exponent_is_not_converted) {
    for_both_backends([&] {
        guest<uint32_t>()[5] = 0xDEADBEEF;
        const Upload &result = upload(texture(SCE_GXM_TEXTURE_FORMAT_SE5M9M9M9_BGR, SCE_GXM_TEXTURE_LINEAR, 32, 32));
        EXPECT_EQ(result.format, SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9);
        EXPECT_EQ(result.at<uint32_t>(5, 0), 0xDEADBEEF);
    });
}

TEST_F(TextureUploadTest, yuv420_chroma_follows_the_aligned_luma) {
    // a stride of 24 for a width of 20, and 7 lines are stored as 8
    constexpr uint32_t luma_size = 24 * 8;
    std::memset(guest<uint8_t>(), 128, luma_size);
    // a high V and a low U make red
    std::memset(guest<uint8_t>() + luma_size, 90, luma_size / 4);
    std::memset(guest<uint8_t>() + luma_size + luma_size / 4, 240, luma_size / 4);
    const Upload &result = upload(texture(SCE_GXM_TEXTURE_FORMAT_YUV420P3_CSC0, SCE_GXM_TEXTURE_LINEAR, 20, 7, 0));
    EXPECT_GE(result.stride, 24);
    for (uint32_t y = 0; y < 7; y++) {
        for (uint32_t x = 0; x < 20; x++)
            ASSERT_EQ(result.at<uint32_t>(x, y), result.at<uint32_t>(0, 0)) << x << ", " << y;
    }
    EXPECT_GT(result.at<uint32_t>(0, 0) & 0xFF, 240);
}

TEST_F(TextureUploadTest, yuv420_is_only_read_linear) {
    for (const SceGxmTextureType type : { SCE_GXM_TEXTURE_TILED, SCE_GXM_TEXTURE_SWIZZLED }) {
        cache.uploads.clear();
        cache.upload_texture(texture(SCE_GXM_TEXTURE_FORMAT_YUV420P2_CSC0, type, 64, 64), mem);
        EXPECT_TRUE(cache.uploads.empty());
    }
}

TEST_F(TextureUploadTest, arbitrary_mips_use_the_halved_layout) {
    // 100x65 is stored as 128x128, so the first mip is stored as 64x64 and the second one as 32x32
    uint32_t *texels = guest<uint32_t>();
    uint32_t offset = 0;
    for (uint32_t size = 128; size >= 32; size /= 2) {
        for (uint32_t y = 0; y < size; y++) {
            for (uint32_t x = 0; x < size; x++)
                texels[offset + renderer::texture::encode_morton(x, y, size, size)] = (size << 16) | (y << 8) | x;
        }
        offset += size * size;
    }
    upload(texture(SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY, 100, 65, 3));
    ASSERT_EQ(cache.uploads.size(), 3);
    for (uint32_t mip = 0; mip < 3; mip++) {
        const Upload &result = cache.uploads[mip];
        ASSERT_EQ(result.width, 100 >> mip);
        ASSERT_EQ(result.height, 65 >> mip);
        for (uint32_t y = 0; y < result.height; y++) {
            for (uint32_t x = 0; x < result.width; x++)
                ASSERT_EQ(result.at<uint32_t>(x, y), ((128 >> mip) << 16) | (y << 8) | x) << "mip " << mip;
        }
    }
}

TEST_F(TextureUploadTest, vulkan_staging_size_holds_every_upload) {
    cache.support_dxt = true;
    constexpr std::array formats = { SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, SCE_GXM_TEXTURE_FORMAT_U8_R111, SCE_GXM_TEXTURE_FORMAT_U2F10F10F10_ABGR,
        SCE_GXM_TEXTURE_FORMAT_P4_ABGR, SCE_GXM_TEXTURE_FORMAT_P8_ABGR, SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR, SCE_GXM_TEXTURE_FORMAT_YUV420P2_CSC0,
        SCE_GXM_TEXTURE_FORMAT_YUV420P3_CSC0, SCE_GXM_TEXTURE_FORMAT_YUYV422_CSC0 };
    constexpr std::array types = { SCE_GXM_TEXTURE_LINEAR, SCE_GXM_TEXTURE_TILED, SCE_GXM_TEXTURE_SWIZZLED, SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY };
    // the first one stands for a texture without a mip chain
    for (const uint32_t mip_count : { 0, 1, 7 }) {
        for (const SceGxmTextureFormat format : formats) {
            for (const SceGxmTextureType type : types) {
                const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
                if (gxm::is_yuv_format(base_format) && type != SCE_GXM_TEXTURE_LINEAR)
                    continue;
                for (const uint32_t width : { 2, 8, 10, 16, 20, 32, 36, 100, 128 }) {
                    for (const uint32_t height : { 2, 8, 16, 34, 64 }) {
                        if (type == SCE_GXM_TEXTURE_SWIZZLED && !(std::has_single_bit(width) && std::has_single_bit(height)))
                            continue;
                        SceGxmTexture gxm_texture = texture(format, type, width, height, mip_count);
                        gxm_texture.palette_addr = block >> 6;
                        upload(gxm_texture);
                        size_t uploaded = 0;
                        for (const Upload &level : cache.uploads)
                            uploaded += level.pixels.size();
                        EXPECT_LE(uploaded, vulkan::texture::get_staging_size(gxm_texture, vulkan::texture::translate_format(cache.uploads[0].format), static_cast<uint32_t>(cache.uploads.size())))
                            << std::hex << format << ' ' << type << std::dec << ' ' << width << 'x' << height << ", " << cache.uploads.size() << " levels";
                    }
                }
            }
        }
    }
}

TEST_F(TextureUploadTest, vulkan_staging_size_holds_strided_textures) {
    for (const SceGxmTextureFormat format : { SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, SCE_GXM_TEXTURE_FORMAT_P4_ABGR, SCE_GXM_TEXTURE_FORMAT_YUV420P3_CSC0 }) {
        for (const uint32_t stride : { 8, 24, 64, 72, 400 }) {
            SceGxmTexture gxm_texture = texture(format, SCE_GXM_TEXTURE_LINEAR_STRIDED, 4, 16);
            gxm_texture.palette_addr = block >> 6;
            // the stride is held by fields these textures have no other use for
            const uint32_t words = stride / 4 - 1;
            gxm_texture.mip_filter = words & 1;
            gxm_texture.min_filter = (words >> 1) & 3;
            gxm_texture.mip_count = (words >> 3) & 0xF;
            gxm_texture.lod_bias = (words >> 7) & 0x3F;
            ASSERT_EQ(gxm::get_stride_in_bytes(gxm_texture), stride);
            const Upload &result = upload(gxm_texture);
            EXPECT_LE(result.pixels.size(), vulkan::texture::get_staging_size(gxm_texture, vulkan::texture::translate_format(result.format), 1))
                << std::hex << format << std::dec << ' ' << stride;
        }
    }
}

// The first color is lower than the second one, which selects the mode with 3 colors and transparency only in BC1
constexpr std::array<uint8_t, 8> reversed_color_block = { 0x00, 0x00, 0xFF, 0xFF, 0b11100100, 0b11100100, 0b11100100, 0b11100100 };

static std::array<uint32_t, 16> decompress(const uint8_t format_id, const std::vector<uint8_t> &block) {
    std::array<uint32_t, 16> texels;
    renderer::texture::decompress_bc_image(4, 4, block.data(), texels.data(), format_id);
    return texels;
}

TEST(TextureFormat, bc1_has_a_mode_with_3_colors) {
    const auto texels = decompress(1, { reversed_color_block.begin(), reversed_color_block.end() });
    EXPECT_EQ(texels[0], 0xFF000000);
    EXPECT_EQ(texels[1], 0xFFFFFFFF);
    EXPECT_EQ(texels[2], 0xFF7F7F7F);
    EXPECT_EQ(texels[3], 0);
}

TEST(TextureFormat, bc2_and_bc3_always_have_4_colors) {
    // every alpha is opaque
    std::vector<uint8_t> bc2(8, 0xFF);
    bc2.insert(bc2.end(), reversed_color_block.begin(), reversed_color_block.end());
    std::vector<uint8_t> bc3 = { 0xFF, 0xFF, 0, 0, 0, 0, 0, 0 };
    bc3.insert(bc3.end(), reversed_color_block.begin(), reversed_color_block.end());
    for (const auto &texels : { decompress(2, bc2), decompress(3, bc3) }) {
        EXPECT_EQ(texels[0], 0xFF000000);
        EXPECT_EQ(texels[1], 0xFFFFFFFF);
        EXPECT_EQ(texels[2], 0xFF555555);
        EXPECT_EQ(texels[3], 0xFFAAAAAA);
    }
}

TEST(TextureFormat, vulkan_has_a_format_for_every_texture) {
    // bits 24 to 28 and bit 31 select the format, some values are not used
    for (const uint32_t value : { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
             0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F,
             0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x90, 0x91, 0x92, 0x94, 0x95, 0x98, 0x99, 0x9A }) {
        const auto format = static_cast<SceGxmTextureBaseFormat>(value << 24);
        EXPECT_NE(vulkan::texture::translate_format(format), vk::Format::eUndefined) << std::hex << value;
    }
}

TEST(TextureFormat, vulkan_10_bit_formats_have_the_first_component_in_the_lower_bits) {
    // ABGR has red in the lower bits, and its swizzle is the identity
    EXPECT_EQ(vulkan::texture::translate_format(SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10), vk::Format::eA2B10G10R10UnormPack32);
    EXPECT_EQ(vulkan::color::translate_format(SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10), vk::Format::eA2B10G10R10UnormPack32);
    EXPECT_EQ(vulkan::texture::translate_swizzle(SCE_GXM_TEXTURE_FORMAT_U2U10U10U10_ABGR).r, vk::ComponentSwizzle::eR);
    EXPECT_EQ(vulkan::texture::translate_swizzle(SCE_GXM_TEXTURE_FORMAT_U2U10U10U10_ARGB).r, vk::ComponentSwizzle::eB);
}

TEST(TextureFormat, vulkan_10_bit_surfaces_are_synced_in_the_order_of_their_swizzle) {
    constexpr uint32_t r = 0x155, g = 0x2C3, b = 0x07F, a = 2;
    const std::pair<SceGxmColorFormat, uint32_t> formats[] = {
        { SCE_GXM_COLOR_FORMAT_U2U10U10U10_ABGR, (a << 30) | (b << 20) | (g << 10) | r },
        { SCE_GXM_COLOR_FORMAT_U2U10U10U10_ARGB, (a << 30) | (r << 20) | (g << 10) | b },
        { SCE_GXM_COLOR_FORMAT_U10U10U10U2_RGBA, (r << 22) | (g << 12) | (b << 2) | a },
        { SCE_GXM_COLOR_FORMAT_U10U10U10U2_BGRA, (b << 22) | (g << 12) | (r << 2) | a },
    };
    for (const auto &[format, expected] : formats) {
        // what the image holds
        std::array<uint32_t, 3> pixels;
        pixels.fill((a << 30) | (b << 20) | (g << 10) | r);
        const uint32_t untouched = pixels[2];
        vulkan::color::repack_a2b10g10r10(pixels.data(), 2, vulkan::color::translate_swizzle(format));
        EXPECT_EQ(pixels[0], expected) << std::hex << format;
        EXPECT_EQ(pixels[1], expected) << std::hex << format;
        EXPECT_EQ(pixels[2], untouched) << std::hex << format;
    }
}

TEST(TextureFormat, vulkan_4_bit_swizzles_without_alpha) {
    // the same components as the format with an alpha, which reads as one
    const std::pair<SceGxmTextureFormat, SceGxmTextureFormat> formats[] = {
        { SCE_GXM_TEXTURE_FORMAT_X4U4U4U4_1BGR, SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ABGR },
        { SCE_GXM_TEXTURE_FORMAT_X4U4U4U4_1RGB, SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB },
        { SCE_GXM_TEXTURE_FORMAT_U4U4U4X4_RGB1, SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_RGBA },
        { SCE_GXM_TEXTURE_FORMAT_U4U4U4X4_BGR1, SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_BGRA },
    };
    for (const auto &[opaque, with_alpha] : formats) {
        const vk::ComponentMapping swizzle = vulkan::texture::translate_swizzle(opaque);
        const vk::ComponentMapping reference = vulkan::texture::translate_swizzle(with_alpha);
        EXPECT_EQ(swizzle.r, reference.r);
        EXPECT_EQ(swizzle.g, reference.g);
        EXPECT_EQ(swizzle.b, reference.b);
        EXPECT_EQ(swizzle.a, vk::ComponentSwizzle::eOne);
    }
}

TEST(TextureFormat, gl_reads_the_shared_exponent) {
    constexpr auto format = SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9;
    EXPECT_EQ(gl::texture::translate_internal_format(format), GL_RGB9_E5);
    EXPECT_EQ(gl::texture::translate_format(format), GL_RGB);
    EXPECT_EQ(gl::texture::translate_type(format), GL_UNSIGNED_INT_5_9_9_9_REV);
}
