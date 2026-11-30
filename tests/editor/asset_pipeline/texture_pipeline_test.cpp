#include "editor/asset_pipeline/asset_pipeline_system.hpp"
#include "editor/asset_pipeline/scene_importer.hpp"
#include "editor/asset_pipeline/texture_compaction.hpp"
#include "file_text.hpp"
#include "ktx_fixture.hpp"
#include "resource_services.hpp"
#include "runtime/engine_config.hpp"
#include "runtime/render/resources/gpu_texture.hpp"
#include "runtime/resource/codecs/texture_resource_codec.hpp"
#include "runtime/resource/mesh_storage.hpp"
#include "runtime/resource/resource_system.hpp"
#include "runtime/scene/mesh_renderer.hpp"
#include "runtime/scene/scene.hpp"
#include "runtime/schema/material_generated.h"
#include "runtime/schema/texture_generated.h"
#include "runtime/task/task_system.hpp"
#include "runtime/task/thread_system.hpp"
#include "runtime/utils/path_utils.hpp"
#include "runtime/world/world_system.hpp"
#include "utf8_fixture.hpp"

#include <basisu/encoder/basisu_enc.h>
#include <basisu/transcoder/basisu_transcoder.h>
#include <flatbuffers/verifier.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{

using namespace engine;

constexpr const char* material_guid = "b0000000-0000-4000-8000-000000000001";
constexpr const char* mesh_guid = "b0000000-0000-4000-8000-000000000002";
constexpr const char* scene_guid = "b0000000-0000-4000-8000-000000000003";

// Generated 4x4 solid-color images keep tests independent from image tools at runtime.
constexpr unsigned char red_png[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44,
    0x52, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x08, 0x06, 0x00, 0x00, 0x00, 0xa9,
    0xf1, 0x9e, 0x7e, 0x00, 0x00, 0x00, 0x12, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8,
    0xcf, 0xc0, 0xf0, 0x1f, 0x19, 0x33, 0x90, 0x2e, 0x00, 0x00, 0x3c, 0x40, 0x1f, 0xe1, 0xe0,
    0x81, 0x77, 0xb4, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
constexpr unsigned char blue_png[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44,
    0x52, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x08, 0x06, 0x00, 0x00, 0x00, 0xa9,
    0xf1, 0x9e, 0x7e, 0x00, 0x00, 0x00, 0x11, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x60,
    0x60, 0xf8, 0xff, 0x1f, 0x15, 0x93, 0x2c, 0x00, 0x00, 0x1c, 0x60, 0x1f, 0xe1, 0xb6, 0x90,
    0xec, 0xe7, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
constexpr unsigned char jpeg[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x48,
    0x00, 0x48, 0x00, 0x00, 0xff, 0xe1, 0x00, 0x4c, 0x45, 0x78, 0x69, 0x66, 0x00, 0x00, 0x4d, 0x4d,
    0x00, 0x2a, 0x00, 0x00, 0x00, 0x08, 0x00, 0x01, 0x87, 0x69, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xa0, 0x01, 0x00, 0x03, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xa0, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
    0x00, 0x04, 0xa0, 0x03, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00,
    0x00, 0x00, 0xff, 0xed, 0x00, 0x38, 0x50, 0x68, 0x6f, 0x74, 0x6f, 0x73, 0x68, 0x6f, 0x70, 0x20,
    0x33, 0x2e, 0x30, 0x00, 0x38, 0x42, 0x49, 0x4d, 0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x38, 0x42, 0x49, 0x4d, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0xd4, 0x1d, 0x8c, 0xd9,
    0x8f, 0x00, 0xb2, 0x04, 0xe9, 0x80, 0x09, 0x98, 0xec, 0xf8, 0x42, 0x7e, 0xff, 0xc0, 0x00, 0x11,
    0x08, 0x00, 0x04, 0x00, 0x04, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xff,
    0xc4, 0x00, 0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
    0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04,
    0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41,
    0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1,
    0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19,
    0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
    0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
    0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84,
    0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2,
    0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9,
    0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
    0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3,
    0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03,
    0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00, 0x02, 0x01,
    0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00, 0x01, 0x02,
    0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32,
    0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72,
    0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29,
    0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53,
    0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73,
    0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a,
    0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8,
    0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6,
    0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4,
    0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff,
    0xdb, 0x00, 0x43, 0x00, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x03, 0x02, 0x02, 0x03, 0x05, 0x03,
    0x03, 0x03, 0x05, 0x06, 0x05, 0x05, 0x05, 0x05, 0x06, 0x08, 0x06, 0x06, 0x06, 0x06, 0x06, 0x08,
    0x0a, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0c,
    0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0e, 0x0e, 0x0e, 0x0e, 0x0e, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f,
    0x0f, 0x0f, 0x0f, 0x0f, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x02, 0x02, 0x02, 0x04, 0x04, 0x04, 0x07,
    0x04, 0x04, 0x07, 0x10, 0x0b, 0x09, 0x0b, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10,
    0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10,
    0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10,
    0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0xff, 0xdd, 0x00, 0x04, 0x00, 0x01, 0xff,
    0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0xf8, 0xbe, 0x8a,
    0x28, 0xaf, 0xe5, 0x33, 0xfd, 0xfc, 0x3f, 0xff, 0xd9};

bool expect(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "texture pipeline: %s\n", message);
    }
    return condition;
}

bool write(const std::filesystem::path& path, std::string_view content)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    stream.close();
    return static_cast<bool>(stream);
}

template <std::size_t Size>
bool write_image(const std::filesystem::path& path, const unsigned char (&bytes)[Size])
{
    return write(path, {reinterpret_cast<const char*>(bytes), Size});
}

std::string read(const std::filesystem::path& path)
{
    std::string text;
    return test_support::read_text(path, text) ? text : std::string{};
}

std::string meta(std::string_view guid, std::string_view importer)
{
    return "guid = \"" + std::string(guid) + "\"\nimporter = \"" + std::string(importer) +
           "\"\nmeta_version = 1\n";
}

struct Fixture
{
    std::filesystem::path root;

    bool initialize()
    {
        std::error_code error;
        const auto temporary = std::filesystem::temp_directory_path(error);
        if (error)
        {
            return false;
        }
        root = temporary /
               ("engine-texture-test-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        for (const auto* directory : {"assets", "cache", "settings"})
        {
            std::filesystem::create_directories(root / directory, error);
            if (error)
            {
                return false;
            }
        }
        return write(root / "settings/editor-import.toml", "[common]\nimport_threads = 8\n");
    }

    ~Fixture() noexcept
    {
        std::error_code error;
        if (!root.empty())
        {
            std::filesystem::remove_all(root, error);
        }
    }
};

const schema::AssetEntryT* entry(const engine::editor::AssetPipelineSystem& pipeline,
                                 std::string_view path)
{
    for (const auto& resource : pipeline.catalog().entries)
    {
        if (resource->path == path)
        {
            return resource.get();
        }
    }
    return nullptr;
}

bool build(engine::editor::AssetPipelineSystem& pipeline, const Fixture& fixture)
{
    if (!pipeline.build_assets(fixture.root))
    {
        std::fprintf(stderr, "texture pipeline import: %s\n", pipeline.last_error().c_str());
        return false;
    }
    return true;
}

bool texture(const Fixture& fixture, std::string_view guid, schema::TextureDataT& data)
{
    ResourceCatalog catalog;
    ByteBuffer payload;
    if (!ResourceSystem::read_catalog(fixture.root / "cache", catalog) ||
        !ResourceSystem::read_resource(catalog, {{"content", fixture.root / "cache"}}, guid,
                                       payload))
    {
        return false;
    }
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t*>(payload.data()),
                                   payload.size());
    if (!schema::VerifyTextureDataBuffer(verifier))
    {
        return false;
    }
    schema::GetTextureData(payload.data())->UnPackTo(&data);
    return true;
}

std::string dds_image(std::string_view fourcc, std::uint32_t width, std::uint32_t height,
                      std::span<const std::uint8_t> blocks)
{
    std::string bytes(128, '\0');
    const auto u32 = [&](std::size_t offset, std::uint32_t value)
    {
        for (std::size_t byte = 0; byte < 4; ++byte)
        {
            bytes[offset + byte] = static_cast<char>((value >> (8 * byte)) & 0xff);
        }
    };
    bytes.replace(0, 4, "DDS ");
    u32(4, 124);
    u32(8, 0x81007);
    u32(12, height);
    u32(16, width);
    u32(20, static_cast<std::uint32_t>(blocks.size()));
    u32(76, 32);
    u32(80, 4);
    bytes.replace(84, 4, fourcc);
    u32(108, 0x1000);
    bytes.append(reinterpret_cast<const char*>(blocks.data()), blocks.size());
    return bytes;
}

bool dds_tests()
{
    Fixture fixture;
    ThreadSystem threads;
    TaskSystem tasks(threads, {"Editor", 4, TaskPriority::low});
    editor::AssetPipelineSystem pipeline(tasks);
    if (!fixture.initialize() || !threads.initialize({}) || !tasks.initialize({}) ||
        !pipeline.initialize({}))
    {
        return false;
    }
    constexpr auto normal_guid = "b3000000-0000-4000-8000-000000000001";
    constexpr auto orm_guid = "b3000000-0000-4000-8000-000000000002";
    constexpr auto color_guid = "b3000000-0000-4000-8000-000000000003";
    constexpr std::string_view options =
        "[texture]\nstorage=\"native\"\nformat=\"rgba8\"\nmipmaps=false\n";
    const auto assets = fixture.root / "assets";
    const auto normal_meta = assets / "normal.dds.meta";
    const auto normal_linear = meta(normal_guid, "texture").append(options).append("srgb=false\n");
    constexpr std::array<std::uint8_t, 32> normal_blocks = {
        128, 128, 0, 0, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0, 0, 0,
        128, 128, 0, 0, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0, 0, 0};
    // BC3 alpha is 128 and the RGB565 endpoint is (0, 65, 107).
    constexpr std::array<std::uint8_t, 16> color_block = {128, 128, 0,  0, 0, 0, 0, 0,
                                                          13,  2,   13, 2, 0, 0, 0, 0};
    const auto normal_dds = dds_image("ATI2", 5, 3, normal_blocks);
    const auto color_dds = dds_image("DXT5", 4, 4, color_block);
    const auto normal_options = "normal_flip_green=true\nnormal_reconstruct_z=true\n";
    if (!expect(write(assets / "normal.dds", normal_dds) && write(assets / "orm.dds", color_dds) &&
                    write(assets / "color.dds", color_dds) &&
                    write(normal_meta, normal_linear + normal_options) &&
                    write(assets / "orm.dds.meta",
                          meta(orm_guid, "texture")
                              .append(options)
                              .append("srgb=false\nchannel_map=[\"one\",\"g\",\"b\",\"a\"]\n")) &&
                    write(assets / "color.dds.meta", meta(color_guid, "texture").append(options)) &&
                    build(pipeline, fixture),
                "import BC5 normals and BC3 color and ORM maps directly"))
    {
        return false;
    }
    schema::TextureDataT normal, orm, color;
    const auto near_pixel = [](const auto& data, std::array<int, 4> expected)
    {
        if (data.data.size() != std::size_t{data.width} * data.height * 4 || data.data.empty())
        {
            return false;
        }
        for (std::size_t offset = 0; offset < data.data.size(); ++offset)
        {
            if (std::abs(data.data[offset] - expected[offset % 4]) > 8)
            {
                return false;
            }
        }
        return true;
    };
    if (!expect(texture(fixture, normal_guid, normal) && normal.width == 5 && normal.height == 3 &&
                    !normal.srgb && near_pixel(normal, {128, 191, 238, 255}) &&
                    texture(fixture, orm_guid, orm) && !orm.srgb &&
                    near_pixel(orm, {255, 65, 107, 128}) && texture(fixture, color_guid, color) &&
                    color.srgb && near_pixel(color, {0, 65, 107, 128}),
                "transforms preserve dimensions, sRGB settings and unaffected channels") ||
        !expect(build(pipeline, fixture) && pipeline.last_build().imported == 0,
                "unchanged DDS textures reuse their cache") ||
        !expect(write(normal_meta, normal_linear + "normal_reconstruct_z=true\n") &&
                    build(pipeline, fixture) && pipeline.last_build().imported == 1 &&
                    texture(fixture, normal_guid, normal) &&
                    near_pixel(normal, {128, 64, 238, 255}),
                "changing the import parameters rebuilds only the affected texture"))
    {
        return false;
    }
    const auto catalog = read(fixture.root / "cache/catalog.bin");
    const auto generated = fixture.root / "cache/gen" / normal_guid;
    const auto stable = read(generated);
    for (const auto* invalid :
         {"normal_flip_green=true", "normal_reconstruct_z=\"true\"",
          "channel_map=[\"r\",\"g\",\"b\"]", "channel_map=[\"r\",\"g\",\"b\",\"invalid\"]"})
    {
        if (!expect(
                write(normal_meta, meta(normal_guid, "texture").append(options).append(invalid)) &&
                    !pipeline.build_assets(fixture.root) &&
                    read(fixture.root / "cache/catalog.bin") == catalog &&
                    read(generated) == stable,
                "invalid pixel transforms preserve the last published texture"))
        {
            return false;
        }
    }
    return expect(write(normal_meta, normal_linear + normal_options) &&
                      write(assets / "normal.dds", std::string_view(normal_dds).substr(0, 143)) &&
                      !pipeline.build_assets(fixture.root) && read(generated) == stable,
                  "reject a truncated DDS base level without publishing");
}

bool transcode(const schema::TextureDataT& texture, bool red)
{
    basist::basisu_transcoder transcoder;
    const auto size = static_cast<std::uint32_t>(texture.data.size());
    std::array<std::uint8_t, 64> pixels{};
    if (!transcoder.validate_file_checksums(texture.data.data(), size, true) ||
        !transcoder.start_transcoding(texture.data.data(), size) ||
        !transcoder.transcode_image_level(texture.data.data(), size, 0, 0, pixels.data(), 16,
                                          basist::transcoder_texture_format::cTFRGBA32))
    {
        return false;
    }
    return pixels[red ? 0 : 2] > 220 && pixels[red ? 2 : 0] < 30 && pixels[3] == 255;
}

bool shader_dependencies(engine::editor::AssetPipelineSystem& pipeline, const Fixture& fixture)
{
    constexpr const char* shader_guid = "b0000000-0000-4000-8000-000000000010";
    constexpr std::array sources = {"vs_cube.sc",          "fs_cube.sc",
                                    "varying.def.sc",      "pbr_helpers.sh",
                                    "vsm/vsm_fragment.sh", "material_helpers.sh",
                                    "csm_helpers.sh",      "pbr_surface.sh",
                                    "pbr_lighting.sh",     "local_shadow_helpers.sh",
                                    "cluster/lighting.sh", "fs_surface.sc",
                                    "dfg_approx.sh",       "hex_tiling.sh",
                                    "cube_fragment.sh",    "surface_fragment.sh",
                                    "terrain_surface.sh",  "pbr_surface_types.sh",
                                    "rvt_surface.sh",      "rvt_cache.sh",
                                    "vsm/vsm_address.sh"};
    constexpr std::array identities = {
        "b0000000-0000-4000-8000-000000000011", "b0000000-0000-4000-8000-000000000012",
        "b0000000-0000-4000-8000-000000000013", "b0000000-0000-4000-8000-000000000014",
        "b0000000-0000-4000-8000-000000000015", "b0000000-0000-4000-8000-000000000016",
        "b0000000-0000-4000-8000-000000000017", "b0000000-0000-4000-8000-000000000018",
        "b0000000-0000-4000-8000-000000000019", "b0000000-0000-4000-8000-00000000001a",
        "b0000000-0000-4000-8000-00000000001b", "b0000000-0000-4000-8000-00000000001c",
        "b0000000-0000-4000-8000-00000000001d", "b0000000-0000-4000-8000-00000000001e",
        "b0000000-0000-4000-8000-00000000001f", "b0000000-0000-4000-8000-000000000020",
        "b0000000-0000-4000-8000-000000000021", "b0000000-0000-4000-8000-000000000022",
        "b0000000-0000-4000-8000-000000000023", "b0000000-0000-4000-8000-000000000024",
        "b0000000-0000-4000-8000-000000000025"};
    const auto upstream = std::filesystem::path(ENGINE_TEST_SOURCE_DIR).parent_path() /
                          "src/engine/runtime/render/shaders";
    for (std::size_t index = 0; index < sources.size(); ++index)
    {
        const auto content = read(upstream / sources[index]);
        auto target = fixture.root / "assets" / sources[index];
        std::error_code directory_error;
        std::filesystem::create_directories(target.parent_path(), directory_error);
        if (directory_error)
        {
            return false;
        }
        if (content.empty() || !write(target, content))
        {
            return false;
        }
        target += ".meta";
        if (!write(target, meta(identities[index], "source")))
        {
            return false;
        }
    }
    const std::string descriptor =
        std::string("vertex=\"") + identities[0] + "\"\nfragment=\"" + identities[1] +
        "\"\nvarying=\"" + identities[2] + "\"\nsurface_fragment=\"" + identities[11] +
        "\"\n[[samplers]]\nname=\"baseColorTexture\"\nuniform=\"s_base_color\"\nstage=0\n"
        "default_texture=\"builtin://textures/white-srgb\"\n"
        "[[samplers]]\nname=\"normalTexture\"\nuniform=\"s_normal\"\nstage=1\n"
        "default_texture=\"builtin://textures/flat-normal\"\n"
        "[[samplers]]\nname=\"ormTexture\"\nuniform=\"s_orm\"\nstage=2\n"
        "default_texture=\"builtin://textures/white-linear\"\n";
    const auto path = fixture.root / "assets/custom.shader";
    auto metadata = path;
    metadata += ".meta";
    if (!write(path, descriptor) || !write(metadata, meta(shader_guid, "shader")) ||
        !build(pipeline, fixture))
    {
        return false;
    }
    const auto* shader = entry(pipeline, "custom.shader");
    if (!expect(shader && shader->dependencies.size() == 3 &&
                    std::find(shader->dependencies.begin(), shader->dependencies.end(),
                              "00000000-0000-4000-8000-000000000006") !=
                        shader->dependencies.end() &&
                    std::none_of(shader->dependencies.begin(), shader->dependencies.end(),
                                 [&](const auto& guid)
                                 {
                                     return std::find(identities.begin(), identities.end(), guid) !=
                                            identities.end();
                                 }),
                "shader runtime dependencies include defaults and exclude compile-only sources"))
    {
        return false;
    }
    auto stable = read(fixture.root / "cache/catalog.bin");
    for (const auto* uniform :
         {"u_ambient_occlusion", "s_ambient_occlusion", "u_assao_params", "u_assao_rect",
          "u_hdr_params", "u_hdr_texel", "s_hdr_scene", "s_hdr_bloom", "u_cluster_grid",
          "u_frame_inputs", "u_frame_valid", "u_planar_projection", "s_lightmap"})
    {
        const auto extra = std::string("[[samplers]]\nname=\"reserved\"\nuniform=\"") + uniform +
                           "\"\nstage=3\ndefault_texture=\"builtin://textures/white-linear\"\n";
        if (!expect(write(path, descriptor + extra) && !pipeline.build_assets(fixture.root) &&
                        read(fixture.root / "cache/catalog.bin") == stable,
                    "reserved renderer uniforms fail import without replacing the catalog"))
        {
            return false;
        }
    }
    if (!expect(
            write(path, descriptor +
                            "[[samplers]]\nname=\"reserved_slot\"\nuniform=\"s_extra\"\n"
                            "stage=11\ndefault_texture=\"builtin://textures/white-linear\"\n") &&
                !pipeline.build_assets(fixture.root) &&
                read(fixture.root / "cache/catalog.bin") == stable,
            "AO sampler slot 11 is reserved during import"))
    {
        return false;
    }
    const std::string scene_sampler =
        "[[samplers]]\nname=\"sceneColor\"\nuniform=\"s_scene_color\"\nsource=\"scene_color\"\n";
    if (!expect(write(path, descriptor + scene_sampler) && build(pipeline, fixture),
                "frame texture source does not require a resource GUID or default texture"))
    {
        return false;
    }
    shader = entry(pipeline, "custom.shader");
    if (!expect(shader && shader->dependencies.size() == 3,
                "frame texture source does not enter the resource dependency graph"))
    {
        return false;
    }
    stable = read(fixture.root / "cache/catalog.bin");
    for (const auto* invalid :
         {"stage=8\n", "exposed=true\n", "default_texture=\"builtin://textures/white-linear\"\n"})
    {
        if (!expect(write(path, descriptor + scene_sampler + invalid) &&
                        !pipeline.build_assets(fixture.root) &&
                        read(fixture.root / "cache/catalog.bin") == stable,
                    "frame source rejects wrong fixed stage and material override/default"))
        {
            return false;
        }
    }
    return expect(write(path, descriptor +
                                  "[[samplers]]\nname=\"invalid\"\nuniform=\"s_extra\"\nstage=3\n"
                                  "default_texture=\"" +
                                  test_support::utf8_fixture("color_texture") + "\"\n") &&
                      !pipeline.build_assets(fixture.root) &&
                      read(fixture.root / "cache/catalog.bin") == stable,
                  "shader defaults cannot depend on project textures");
}

bool native_array_layers(editor::AssetPipelineSystem& pipeline, const Fixture& fixture)
{
    const auto root = fixture.root / "assets";
    const auto path = root / "icons.atlas";
    const std::string sources =
        "[atlas]\nmode = \"array\"\nfiles = [\"one.png\",\"icons/one.png\"]\n";
    if (!write(path, sources) || pipeline.build_assets(fixture.root) ||
        pipeline.last_error().find("native texture storage") == std::string::npos)
    {
        return false;
    }
    for (const auto* name : {"one.png", "icons/one.png"})
    {
        const auto* image = entry(pipeline, name);
        if (!image ||
            !write(
                root / (std::string(name) + ".meta"),
                meta(image->guid, "texture") +
                    "\n[texture]\nstorage=\"native\"\nformat=\"auto\"\nmipmaps=true\nsrgb=false\n"))
        {
            return false;
        }
    }
    if (!write_image(root / "one.png", blue_png) || !pipeline.build_assets(fixture.root, "android"))
    {
        std::fprintf(stderr, "%s\n", pipeline.last_error().c_str());
        return false;
    }
    const auto* page = entry(pipeline, "icons.atlas/pages/0");
    schema::TextureDataT array;
    if (!page || !texture(fixture, page->guid, array) || !TextureResourceCodec::validate(array) ||
        array.width != 4 || array.height != 4 || array.mip_count != 3 || array.array_layers != 2 ||
        array.srgb || array.format != schema::TextureFormat::etc2 || array.subresources.size() != 6)
    {
        return false;
    }
    unsigned layer = 0;
    for (const auto* name : {"icons/one.png", "one.png"})
    {
        const auto* original = entry(pipeline, name);
        schema::TextureDataT source;
        if (!original || !texture(fixture, original->guid, source) ||
            source.format != array.format || source.mip_count != array.mip_count)
        {
            return false;
        }
        for (const auto& mip : source.subresources)
        {
            const auto match = std::ranges::find_if(
                array.subresources, [&](const auto& candidate)
                { return candidate.mip() == mip.mip() && candidate.face() == layer; });
            if (match == array.subresources.end() || match->size() != mip.size() ||
                std::memcmp(array.data.data() + match->offset(), source.data.data() + mip.offset(),
                            mip.size()) != 0)
            {
                return false;
            }
        }
        ++layer;
    }
    // Each array input is also a complete single-layer native mip chain.
    schema::TextureDataT image;
    const auto* image_entry = entry(pipeline, "icons/one.png");
    if (!image_entry || !texture(fixture, image_entry->guid, image))
    {
        return false;
    }
    render_detail::PreparedTexture initial;
    initial.data = &image;
    initial.format = bgfx::TextureFormat::ETC2A;
    initial.bytes = render_detail::texture_region_bytes(initial, 0, SIZE_MAX);
    const auto image_bytes = image.data.size();
    if (!expect(initial.batch_size(image_bytes - 1) < image_bytes && !initial.initial_image &&
                    initial.batch_size(image_bytes) == image_bytes && initial.initial_image &&
                    initial.prepare(image_bytes) && initial.pixels.bytes == image.data,
                "a complete image fits exactly in both budgets and preserves every mip"))
    {
        return false;
    }
    std::memcpy(image.data.data(), "VDI", 4);
    if (!expect(initial.batch_size(image_bytes) == image_bytes && initial.prepare(image_bytes) &&
                    !initial.initial_image && initial.pixels.bytes == image.data,
                "raw texels matching a reserved bgfx prefix retain the individual upload path"))
    {
        return false;
    }
    // The packed array stores each layer contiguously. GPU uploads iterate layers within each mip.
    render_detail::PreparedTexture batch;
    batch.data = &array;
    batch.format = bgfx::TextureFormat::ETC2A;
    batch.bytes = render_detail::texture_region_bytes(batch, 0, SIZE_MAX);
    if (!expect(batch.batch_size(31) == 16 && batch.batch_size(32) == 32 &&
                    batch.batch_size(65536) == 96 && batch.prepare(96),
                "native mip batches respect byte budgets and include all array layers"))
    {
        return false;
    }
    auto remaining = batch.view;
    render_detail::TextureRegion region = batch;
    for (unsigned mip = 0; mip < array.mip_count; ++mip)
    {
        for (unsigned face = 0; face < array.array_layers; ++face)
        {
            const auto source = std::ranges::find_if(array.subresources, [&](const auto& part)
            { return part.mip() == mip && part.face() == face; });
            if (!expect(source != array.subresources.end() && region.mip == mip &&
                            region.face == face && region.byte_offset == 0 &&
                            region.bytes == source->size() && remaining.size() >= region.bytes &&
                            std::memcmp(remaining.data(), array.data.data() + source->offset(),
                                        region.bytes) == 0,
                        "batched native array bytes retain the original mip and layer"))
            {
                return false;
            }
            remaining = remaining.subspan(region.bytes);
            region.advance();
        }
    }
    if (!expect(remaining.empty() && region.bytes == 0 && region.mip == array.mip_count,
                "batch cursor ends after the final subresource"))
    {
        return false;
    }
    const auto* atlas_entry = entry(pipeline, "icons.atlas");
    if (!atlas_entry)
    {
        return false;
    }
    const auto material_path = root / "lamp.material";
    const std::string binding = "shader=\"00000000-0000-4000-8000-000000000013\"\n"
        "[[textures]]\nname=\"emissionTexture\"\natlas=\"" + atlas_entry->guid + "\"\nmember=\"";
    if (!write(material_path, binding + "one.png\"\n") ||
        !pipeline.build_assets(fixture.root, "android"))
    {
        std::fprintf(stderr, "Material import: %s\n", pipeline.last_error().c_str());
        return false;
    }
    const auto* material_entry = entry(pipeline, "lamp.material");
    page = entry(pipeline, "icons.atlas/pages/0");
    ResourceCatalog catalog;
    ByteBuffer payload;
    if (!material_entry || !page || material_entry->dependencies.size() != 2 ||
        std::ranges::find(material_entry->dependencies, page->guid) == material_entry->dependencies.end() ||
        !ResourceSystem::read_catalog(fixture.root / "cache", catalog) ||
        !ResourceSystem::read_resource(catalog, {{"content", fixture.root / "cache"}},
                                       material_entry->guid, payload))
    {
        return false;
    }
    flatbuffers::Verifier verify(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    if (!schema::VerifyMaterialDataBuffer(verify))
    {
        return false;
    }
    const auto material = schema::UnPackMaterialData(payload.data());
    if (!expect(material->textures.size() == 1 && material->textures[0]->texture_guid == page->guid &&
                material->parameters.size() == 1 && material->parameters[0]->name == "atlasEmissionLayer" &&
                material->parameters[0]->value.AsFloatValue() &&
                material->parameters[0]->value.AsFloatValue()->value == 1.0f,
                "material resolves its area atlas member to the page and correct layer"))
    {
        return false;
    }
    if (!write(material_path, binding + "missing.png\"\n") ||
        pipeline.build_assets(fixture.root, "android") ||
        pipeline.last_error().find("atlas member not found") == std::string::npos ||
        !write(material_path, binding + "one.png\"\n"))
    {
        return false;
    }
    const auto revision = read(fixture.root / "cache/catalog.bin");
    return expect(write(path, "[atlas]\nmode=\"array\"\nfiles=[\"one.png\"]\n") &&
                      !pipeline.build_assets(fixture.root, "android") &&
                      pipeline.last_error().find("compatible layers") != std::string::npos &&
                      read(fixture.root / "cache/catalog.bin") == revision,
                  "singleton array does not silently create a 2D page");
}

bool atlas_tests()
{
    Fixture fixture;
    ThreadSystem threads;
    TaskSystem tasks(threads, {"Editor", 4, TaskPriority::low});
    editor::AssetPipelineSystem pipeline(tasks);
    EngineConfig config;
    if (!fixture.initialize() || !threads.initialize(config) || !tasks.initialize(config) ||
        !pipeline.initialize(config))
    {
        return false;
    }
    const auto assets = fixture.root / "assets";
    const auto descriptor = assets / "icons.atlas";
    const std::string source = "[atlas]\nfiles = [\"one.png\", \"icons/one.png\"]\ndirectories = "
                               "[\"icons\", \"icons/sub\"]\n"
                               "max_size = 8\npadding = 1\n";
    std::error_code ec;
    std::filesystem::create_directories(assets / "icons/sub", ec);
    if (ec || !write(descriptor, source) || !write_image(assets / "one.png", red_png) ||
        !write_image(assets / "icons/one.png", blue_png) || !build(pipeline, fixture))
    {
        return false;
    }
    const auto* atlas = entry(pipeline, "icons.atlas");
    const auto* first = entry(pipeline, "icons.atlas/pages/0");
    const auto* second = entry(pipeline, "icons.atlas/pages/1");
    if (!expect(
            atlas && first && second && atlas->kind == schema::AssetKind::atlas &&
                atlas->dependencies.size() == 2 &&
                std::ranges::find(atlas->dependencies, first->guid) != atlas->dependencies.end() &&
                std::ranges::find(atlas->dependencies, second->guid) != atlas->dependencies.end() &&
                first->dependencies.empty() && second->dependencies.empty(),
            "atlas uses generated page dependencies and distinct full paths for equal names"))
    {
        return false;
    }
    const Guid first_guid = first->guid;
    const auto first_hash = first->content_hash;
    schema::TextureDataT blue;
    if (!expect(texture(fixture, first_guid, blue) && blue.width == 6 && blue.height == 6 &&
                    blue.data.size() == 144 && blue.data[2] > 220 && blue.data[0] < 32 &&
                    std::equal(blue.data.begin(), blue.data.begin() + 4, blue.data.begin() + 28) &&
                    std::equal(blue.data.end() - 4, blue.data.end(), blue.data.begin() + 28),
                "page covers exact padded extent and extrudes edge texels into every corner") ||
        !build(pipeline, fixture) ||
        !expect(pipeline.last_build().imported == 0,
                "unchanged atlas can reuse every cached resource"))
    {
        return false;
    }
    if (!write_image(assets / "icons/one.png", red_png) ||
        !write_image(assets / "icons/sub/one.png", blue_png) || !build(pipeline, fixture))
    {
        return false;
    }
    const auto* changed = entry(pipeline, "icons.atlas/pages/0");
    const auto* third = entry(pipeline, "icons.atlas/pages/2");
    if (!expect(changed && changed->guid == first_guid && changed->content_hash != first_hash &&
                    third && entry(pipeline, "icons.atlas/pages/3") == nullptr,
                "atlas repacks edits and deduplicates nested directory and file bindings"))
    {
        return false;
    }
    const Guid third_guid = third->guid;
    if (!std::filesystem::remove(assets / "icons/sub/one.png", ec) || ec ||
        !std::filesystem::remove(assets / "icons/sub/one.png.meta", ec) || ec ||
        !build(pipeline, fixture) ||
        !expect(entry(pipeline, "icons.atlas/pages/2") == nullptr &&
                    !std::filesystem::exists(fixture.root / "cache/gen" / third_guid, ec) && !ec,
                "removed directory member drops its generated page"))
    {
        return false;
    }
    const auto meta_path = assets / "one.png.meta";
    const auto old_meta = read(meta_path);
    const auto stable = read(fixture.root / "cache/catalog.bin");
    if (!expect(write(meta_path, old_meta + "\nsrgb = false\n") &&
                    !pipeline.build_assets(fixture.root) &&
                    pipeline.last_error().find("color space") != std::string::npos &&
                    read(fixture.root / "cache/catalog.bin") == stable &&
                    write(meta_path, old_meta),
                "different page color spaces fail without touching published output"))
    {
        return false;
    }
    return expect(write(descriptor, "[atlas]\nfiles=[\"../outside.png\"]\n") &&
                      !pipeline.build_assets(fixture.root) &&
                      read(fixture.root / "cache/catalog.bin") == stable,
                  "escaping the atlas root fails without replacing the active catalog") &&
           expect(native_array_layers(pipeline, fixture),
                  "all native ETC2 array layers and mips match the original imported blocks");
}

bool tests()
{
    Fixture fixture;
    ResourceSystem resources;
    engine::ThreadSystem threads;
    engine::TaskSystem tasks(threads, {"Editor", 4, engine::TaskPriority::low});
    engine::editor::AssetPipelineSystem pipeline(tasks);
    EngineConfig config;
    if (!expect(fixture.initialize(), "initialize the color texture fixture") ||
        !expect(test_support::register_resource_codecs(resources) && resources.initialize(config),
                "initialize color texture resources") ||
        !expect(threads.initialize(config) && tasks.initialize(config),
                "initialize color texture worker domain") ||
        !expect(pipeline.initialize(config), "initialize the color texture import pipeline"))
    {
        return false;
    }
    const auto image_path =
        fixture.root / "assets" / PathUtils::from_utf8(test_support::utf8_fixture("color_texture"));
    auto meta_path = image_path;
    meta_path += ".meta";
    if (!expect(write_image(image_path, red_png) && build(pipeline, fixture),
                "PNG is read through Unicode path and encoded by BasisU"))
    {
        return false;
    }
    const auto* image_entry = entry(pipeline, test_support::utf8_fixture("color_texture"));
    if (!expect(image_entry && image_entry->kind == schema::AssetKind::texture,
                "catalog identifies a texture resource"))
    {
        return false;
    }
    const std::string guid = image_entry->guid;
    const auto generated = fixture.root / "cache/gen" / guid;
    const auto original_meta = read(meta_path);
    schema::TextureDataT data;
    data.schema_version = 3;
    if (!expect(original_meta.find("compression = \"uastc\"") != std::string::npos &&
                    original_meta.find("format = \"auto\"") != std::string::npos &&
                    original_meta.find("srgb") == std::string::npos,
                "new metadata selects UASTC while color space follows LDR/HDR source defaults") ||
        !expect(texture(fixture, guid, data) && data.width == 4 && data.height == 4 &&
                    data.mip_count == 3 && data.srgb &&
                    data.encoding == schema::TextureEncoding::basis && transcode(data, true),
                "GUID cache contains real BasisU data and complete mipmaps") ||
        !expect(build(pipeline, fixture) && pipeline.last_build().imported == 0 &&
                    pipeline.last_build().reused == 1,
                "unchanged texture reuses verified cache"))
    {
        return false;
    }
    auto native_meta = original_meta;
    const auto storage = native_meta.find("storage = \"basis\"");
    if (!expect(storage != std::string::npos, "locate the default texture storage setting"))
    {
        return false;
    }
    native_meta.replace(storage, std::string("storage = \"basis\"").size(), "storage = \"native\"");
    if (!expect(write(meta_path, native_meta) && build(pipeline, fixture) &&
                    texture(fixture, guid, data) &&
                    data.encoding == schema::TextureEncoding::native &&
                    data.format != schema::TextureFormat::auto_format &&
                    data.subresources.size() == 3 && data.data.size() == 48 &&
                    TextureResourceCodec::validate(data),
                "explicit native storage publishes platform blocks with every mip range") ||
        !expect(write(meta_path, original_meta) && build(pipeline, fixture),
                "storage selection preserves source meta identity"))
    {
        return false;
    }
    const auto material_path = fixture.root / "assets/surface.material";
    const auto mesh_path = fixture.root / "assets/quad.mesh";
    const auto scene_path = fixture.root / "assets/main.scene";
    const std::string material = "shader = \"00000000-0000-4000-8000-000000000001\"\n[[textures]]\n"
                                 "name = \"baseColorTexture\"\ntexture = \"" +
                                 guid + "\"\n";
    const std::string mesh =
        "vertices = [[-1,-1,0,0,0,1],[1,-1,0,0,0,1],[1,1,0,0,0,1],[-1,1,0,0,0,1]]\n"
        "indices = [0,1,2,0,2,3]\ntexcoords = [[0,0],[1,0],[1,1],[0,1]]\n"
        "tangents = [[1,0,0,1],[1,0,0,1],[1,0,0,1],[1,0,0,1]]\n"
        "colors = [[1,1,1,1],[1,1,1,1],[1,1,1,1],[1,1,1,1]]\n"
        "[[submeshes]]\nfirst_index=0\nindex_count=3\nmaterial_slot=0\n"
        "[[submeshes]]\nfirst_index=3\nindex_count=3\nmaterial_slot=1\n";
    const std::string scene =
        std::string("name=\"Textured scene\"\nactive_camera=\"1\"\n") +
        "[[nodes]]\nid=\"1\"\nname=\"Camera\"\n[[nodes.components]]\ntype=\"transform\"\n"
        "[[nodes.components]]\ntype=\"camera\"\nprojection=\"orthographic\"\northographic_size=4\n"
        "[[nodes]]\nid=\"2\"\nname=\"Mesh\"\n[[nodes.components]]\ntype=\"transform\"\n"
        "[[nodes.components]]\ntype=\"mesh_renderer\"\nmesh=\"" +
        mesh_guid + "\"\nmaterial=\"" + material_guid + "\"\nadditional_materials=[\"" +
        material_guid +
        "\"]\n[[nodes]]\nid=\"3\"\nname=\"Spot\"\n[[nodes.components]]\ntype=\"transform\"\n"
        "[[nodes.components]]\ntype=\"light\"\nkind=\"spot\"\nrange=12\ninner_angle=15\nouter_"
        "angle=25\n";
    if (!write(material_path, material) ||
        !write(material_path.string() + ".meta", meta(material_guid, "material")) ||
        !write(mesh_path, mesh) || !write(mesh_path.string() + ".meta", meta(mesh_guid, "mesh")) ||
        !write(scene_path, scene) ||
        !write(scene_path.string() + ".meta", meta(scene_guid, "scene")) ||
        !expect(build(pipeline, fixture) && pipeline.last_build().imported == 3,
                "material, extended mesh and scene import together"))
    {
        return false;
    }
    const auto* material_entry = entry(pipeline, "surface.material");
    if (!expect(material_entry && std::find(material_entry->dependencies.begin(),
                                            material_entry->dependencies.end(),
                                            guid) != material_entry->dependencies.end(),
                "material registers texture as a necessary runtime dependency"))
    {
        return false;
    }
    {
        std::unique_ptr<Resource> loaded;
        if (!expect(resources.update_catalog(pipeline.catalog(),
                                             {{"content", fixture.root / "cache"}}) &&
                        test_support::read_resource(resources, scene_guid, loaded) &&
                        engine::resource_detail::data<engine::SceneResource>(loaded.get()),
                    "resource core reads the imported scene entity"))
        {
            return false;
        }
        std::unique_ptr<Resource> mesh_resource;
        std::unique_ptr<Resource> material_resource;
        std::unique_ptr<Resource> texture_resource;
        if (!expect(
                test_support::read_resource(resources, mesh_guid, mesh_resource) &&
                    test_support::read_resource(resources, material_guid, material_resource) &&
                    test_support::read_resource(resources, guid, texture_resource) &&
                    engine::resource_detail::data<engine::MaterialResource>(
                        material_resource.get()) &&
                    engine::resource_detail::data<engine::TextureResource>(texture_resource.get()),
                "pipeline outputs load independently without a recursive cache plugin"))
        {
            return false;
        }
        const auto* imported_mesh =
            engine::resource_detail::data<engine::MeshResource>(mesh_resource.get());
        if (!expect(imported_mesh && engine::mesh_storage::texcoord_count(*imported_mesh) == 4 &&
                        imported_mesh->submeshes.size() == 2,
                    "runtime receives UVs, colors, tangents and material submeshes"))
        {
            return false;
        }
        loaded.reset();
    }
    schema::SceneDataT scene_data;
    schema::SceneDataT roundtrip;
    std::string error;
    if (!expect(engine::editor::SceneImporter::read(scene_path, scene_data, error) &&
                    engine::editor::SceneImporter::write(fixture.root / "settings/roundtrip.scene",
                                                         scene_data, error) &&
                    engine::editor::SceneImporter::read(fixture.root / "settings/roundtrip.scene",
                                                        roundtrip, error) &&
                    scene_data == roundtrip,
                "camera/light/submesh material fields survive scene TOML round trip"))
    {
        return false;
    }
    const std::string linear_meta =
        meta(guid, "texture") +
        "[texture]\nformat=\"rgba8\"\ncompression=\"uastc\"\ncompression_level=2\n"
        "rdo_quality_scalar=0.5\nsrgb=false\nmipmaps=false\n";
    if (!expect(
            write(meta_path, linear_meta) && build(pipeline, fixture) &&
                pipeline.last_build().imported == 3 && pipeline.last_build().reused == 1 &&
                texture(fixture, guid, data) && !data.srgb && data.mip_count == 1 &&
                data.format == schema::TextureFormat::rgba8,
            "texture meta changes reimport dependent material/scene and retain independent mesh") ||
        !expect(write_image(image_path, blue_png) && build(pipeline, fixture) &&
                    pipeline.last_build().imported == 3 && texture(fixture, guid, data) &&
                    transcode(data, false),
                "source edits update BasisU cache and dependents"))
    {
        return false;
    }
    const auto stable_catalog = read(fixture.root / "cache/catalog.bin");
    const auto stable_cache = read(generated);
    auto invalid_scene = scene;
    invalid_scene.replace(invalid_scene.find("range=12"), std::string_view("range=12").size(),
                          "range=-1");
    if (!expect(write(mesh_path,
                      mesh + "[[submeshes]]\nfirst_index=0\nindex_count=3\nmaterial_slot=0\n") &&
                    !pipeline.build_assets(fixture.root) &&
                    read(fixture.root / "cache/catalog.bin") == stable_catalog &&
                    write(mesh_path, mesh),
                "overlapping submesh ranges reject the batch without publishing") ||
        !expect(write(scene_path, invalid_scene) && !pipeline.build_assets(fixture.root) &&
                    read(fixture.root / "cache/catalog.bin") == stable_catalog &&
                    write(scene_path, scene),
                "invalid light settings do not publish a scene"))
    {
        return false;
    }
    for (const auto* invalid :
         {"format=\"invalid\"", "compression=\"invalid\"", "quality=300", "compression_level=5",
          "rdo_quality_scalar=nan", "srgb=3", "mipmaps=\"true\"", "unknown_option=true"})
    {
        if (!expect(write(meta_path, meta(guid, "texture") + "[texture]\n" + invalid + "\n") &&
                        !pipeline.build_assets(fixture.root) &&
                        read(fixture.root / "cache/catalog.bin") == stable_catalog &&
                        read(generated) == stable_cache,
                    "invalid texture meta preserves published catalog and cache"))
        {
            return false;
        }
    }
    if (!expect(write(meta_path, linear_meta) && write(image_path, "broken PNG") &&
                    !pipeline.build_assets(fixture.root) && read(generated) == stable_cache &&
                    write_image(image_path, blue_png),
                "bad image bytes never replace published texture") ||
        !expect(write(material_path, "shader=\"00000000-0000-4000-8000-000000000001\"\n"
                                     "[[textures]]\nname=\"baseColorTexture\"\ntexture=\"b0000000-"
                                     "0000-4000-8000-000000000099\"\n") &&
                    !pipeline.build_assets(fixture.root) && write(material_path, material),
                "missing texture GUID prevents publication"))
    {
        return false;
    }
    const std::string etc_meta = meta(guid, "texture") +
                                 "[texture]\nformat=\"etc2\"\ncompression=\"etc1s\"\ncompression_"
                                 "level=2\nquality=128\nsrgb=true\nmipmaps=true\n";
    if (!expect(write(meta_path, etc_meta) && build(pipeline, fixture) &&
                    texture(fixture, guid, data) && data.mip_count == 3 &&
                    data.format == schema::TextureFormat::etc2 && transcode(data, false),
                "ETC1S uses upstream quality/effort settings and produces valid BasisU data"))
    {
        return false;
    }
    const auto jpeg_path = fixture.root / "assets/picture.jpeg";
    if (!expect(write_image(jpeg_path, jpeg) && build(pipeline, fixture) &&
                    pipeline.last_build().imported == 1,
                "JPEG independently imports through the memory decoder"))
    {
        return false;
    }
    const auto* jpeg_entry = entry(pipeline, "picture.jpeg");
    return expect(jpeg_entry && texture(fixture, jpeg_entry->guid, data) && data.width == 4 &&
                      data.height == 4 && transcode(data, true),
                  "JPEG cache contains transcodable texture pixels") &&
           shader_dependencies(pipeline, fixture);
}

bool additional_source_tests()
{
    Fixture fixture;
    ThreadSystem threads;
    TaskSystem tasks(threads, {"Editor", 4, TaskPriority::low});
    editor::AssetPipelineSystem pipeline(tasks);
    test_support::ResourceServices services(&threads);
    auto& resources = services.core;
    if (!expect(fixture.initialize(), "initialize the HDR texture fixture") ||
        !expect(threads.initialize({}) && tasks.initialize({}), "initialize HDR texture workers") ||
        !expect(pipeline.initialize({}), "initialize the HDR texture import pipeline") ||
        !expect(services.initialize({}), "initialize HDR texture resource loading"))
    {
        return false;
    }
    std::string tga(18, '\0');
    tga[2] = 2;
    tga[12] = 4;
    tga[14] = 4;
    tga[16] = 32;
    tga[17] = 0x28;
    for (int i = 0; i < 16; ++i)
    {
        tga.append("\0\0\xff\xff", 4);
    }
    const unsigned char qoi[] = {'q',  'o',  'i', 'f', 0,    0,    0, 4, 0, 0, 0, 4, 4, 0,
                                 0xff, 0xff, 0,   0,   0xff, 0xce, 0, 0, 0, 0, 0, 0, 0, 1};
    std::string hdr = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 4\n";
    for (int i = 0; i < 16; ++i)
    {
        hdr.append("\x80\x40\x20\x83", 4);
    }
    basisu::imagef exr(4, 4);
    for (std::uint32_t i = 0; i < exr.get_total_pixels(); ++i)
    {
        exr.get_ptr()[i] = basisu::vec4F(4.0F, 2.0F, 1.0F, 1.0F);
    }
    const auto exr_path = fixture.root / "assets/linear.exr";
    const auto exr_filename = PathUtils::to_utf8(exr_path);
    if (!expect(
            write(fixture.root / "assets/color.TGA", tga) &&
                write_image(fixture.root / "assets/color.qoi", qoi) &&
                write(fixture.root / "assets/radiance.hdr", hdr) &&
                basisu::write_exr(exr_filename.c_str(), exr, 4, basisu::WRITE_EXR_NO_COMPRESSION) &&
                build(pipeline, fixture),
            "TGA/QOI/HDR/EXR all import through the same BasisU pipeline") ||
        !expect(resources.update_catalog(pipeline.catalog(), {{"content", fixture.root / "cache"}}),
                "publish expanded texture sources to the runtime catalog"))
    {
        return false;
    }
    for (const auto* path : {"color.TGA", "color.qoi"})
    {
        const auto* asset = entry(pipeline, path);
        schema::TextureDataT data;
        data.schema_version = 3;
        if (!expect(asset && texture(fixture, asset->guid, data) && data.srgb &&
                        data.encoding == schema::TextureEncoding::basis && transcode(data, true),
                    "new LDR source formats retain color and use transcodable Basis data"))
        {
            return false;
        }
    }
    const auto hdr_guid = entry(pipeline, "radiance.hdr")->guid;
    for (const auto* path : {"radiance.hdr", "linear.exr"})
    {
        const auto* asset = entry(pipeline, path);
        std::unique_ptr<Resource> loaded;
        if (!expect(asset && test_support::read_resource(resources, asset->guid, loaded) &&
                        engine::resource_detail::data<engine::TextureResource>(loaded.get()),
                    "runtime codec accepts independently imported Basis HDR texture"))
        {
            return false;
        }
        const auto& data = *engine::resource_detail::data<engine::TextureResource>(loaded.get());
        if (!expect(data.encoding == schema::TextureEncoding::basis && !data.srgb &&
                        data.format == schema::TextureFormat::rgba16f && data.mip_count == 3,
                    "HDR defaults to linear UASTC HDR and complete floating-point mips"))
        {
            return false;
        }
        bgfx::Caps caps{};
        caps.limits.maxTextureSize = 8192;
        caps.formats[bgfx::TextureFormat::RGBA16F] = BGFX_CAPS_FORMAT_TEXTURE_2D;
        engine::ResourceReference source;
        if (!expect(services.load(asset->guid, source), "load resolved HDR texture"))
        {
            return false;
        }
        render_detail::PreparedTexture prepared;
        for (std::uint32_t mip = 0; mip < 3; ++mip)
        {
            prepared.mip = mip;
            if (!expect(prepared.describe(&services.loader, source.handle(), caps, 128) &&
                            prepared.prepare(prepared.bytes) && prepared.format == bgfx::TextureFormat::RGBA16F &&
                            prepared.bytes == (128U >> (mip * 2)) &&
                            (prepared.flags & BGFX_TEXTURE_SRGB) == 0,
                        "prepare one bounded HDR mip at a time"))
            {
                return false;
            }
            std::array<basist::half_float, 4> pixel{};
            std::memcpy(pixel.data(), prepared.view.data(), sizeof(pixel));
            const auto memory = memory_profile::snapshot();
            const auto& staging =
                memory.pools[static_cast<std::size_t>(memory_profile::Pool::texture_prepare)];
            if (memory.mode != memory_profile::Mode::off &&
                !expect(staging.current_bytes >= prepared.bytes && staging.live_allocations == 1,
                        "Prepared HDR pixels hold one traced staging allocation"))
            {
                return false;
            }
            if (!expect(std::abs(basist::half_to_float(pixel[0]) - 4.0F) < 0.15F &&
                            std::abs(basist::half_to_float(pixel[1]) - 2.0F) < 0.15F &&
                            std::abs(basist::half_to_float(pixel[2]) - 1.0F) < 0.15F &&
                            basist::half_to_float(pixel[3]) == 1.0F,
                        "HDR radiance survives all mips"))
            {
                return false;
            }
        }
        prepared = {};
        const auto memory = memory_profile::snapshot();
        const auto& staging =
            memory.pools[static_cast<std::size_t>(memory_profile::Pool::texture_prepare)];
        if (!expect(staging.current_bytes == 0 && staging.live_allocations == 0,
                    "Discarding a prepared mip releases its traced staging allocation"))
        {
            return false;
        }
        prepared.mip = 0;
        if (!expect(!prepared.describe(&services.loader, source.handle(), caps, 127),
                    "HDR upload respects its eight-byte-per-pixel memory budget"))
        {
            return false;
        }
        caps.formats[bgfx::TextureFormat::RGBA16F] = 0;
        if (!expect(!prepared.describe(&services.loader, source.handle(), caps, 168),
                    "missing half-float GPU support fails instead of silently clamping to LDR"))
        {
            return false;
        }
        auto invalid = data;
        invalid.srgb = true;
        if (!expect(!TextureResourceCodec::validate(invalid), "reject mislabeled sRGB HDR data"))
        {
            return false;
        }
        invalid = data;
        invalid.format = schema::TextureFormat::rgba8;
        if (!expect(!TextureResourceCodec::validate(invalid), "reject HDR bytes labeled as LDR"))
        {
            return false;
        }
    }
    if (!expect(build(pipeline, fixture) && pipeline.last_build().imported == 0,
                "all expanded texture formats reuse their verified GUID caches"))
    {
        return false;
    }
    const auto stable = read(fixture.root / "cache/catalog.bin");
    const auto hdr_meta = fixture.root / "assets/radiance.hdr.meta";
    const auto original = read(hdr_meta);
    for (const auto* invalid :
         {"srgb=true", "format=\"rgba8\"", "compression=\"etc1s\"", "rdo_quality_scalar=0.5"})
    {
        if (!expect(write(hdr_meta, meta(hdr_guid, "texture") + "[texture]\n" + invalid + "\n") &&
                        !pipeline.build_assets(fixture.root) &&
                        read(fixture.root / "cache/catalog.bin") == stable,
                    "HDR settings cannot select lossy LDR conversion or ignored controls"))
        {
            return false;
        }
    }
    if (!write(hdr_meta, original))
    {
        return false;
    }
    for (const auto& value :
         {std::array{4.0F, 0.5F}, std::array{-1.0F, 1.0F}, std::array{65504.0F, 1.0F}})
    {
        exr.get_ptr()[0][3] = value[1];
        exr.get_ptr()[0][0] = value[0];
        if (!expect(
                basisu::write_exr(exr_filename.c_str(), exr, 4, basisu::WRITE_EXR_NO_COMPRESSION) &&
                    !pipeline.build_assets(fixture.root) &&
                    read(fixture.root / "cache/catalog.bin") == stable,
                "Basis encoding must reject alpha and out-of-range radiance"))
        {
            return false;
        }
    }
    return true;
}

bool ktx_tests()
{
    Fixture fixture;
    engine::ThreadSystem threads;
    engine::TaskSystem tasks(threads, {"Editor", 4, engine::TaskPriority::low});
    engine::editor::AssetPipelineSystem pipeline(tasks);
    test_support::ResourceServices services(&threads);
    auto& resources = services.core;
    const auto cube_bytes = test_support::ktx_image(true, true, 3);
    const auto lut_bytes = test_support::ktx_image(false, false, 1);
    if (!expect(fixture.initialize() && threads.initialize({}) && tasks.initialize({}) &&
                    pipeline.initialize({}) && services.initialize({}) && !cube_bytes.empty() &&
                    !lut_bytes.empty(),
                "create HDR KTX import fixture") ||
        !expect(write(fixture.root / "assets/reflection.ktx", cube_bytes) &&
                    write(fixture.root / "assets/brdf.ktx", lut_bytes) && build(pipeline, fixture),
                "upstream bimg KTX files import with source-specific default metadata"))
    {
        return false;
    }
    const auto* cube_entry = entry(pipeline, "reflection.ktx");
    const auto* lut_entry = entry(pipeline, "brdf.ktx");
    if (!expect(cube_entry != nullptr && lut_entry != nullptr,
                "KTX sources receive ordinary independent texture GUIDs"))
    {
        return false;
    }
    const auto cube_guid = cube_entry->guid;
    const auto lut_guid = lut_entry->guid;
    const auto meta_path = fixture.root / "assets/reflection.ktx.meta";
    const auto default_meta = read(meta_path);
    std::unique_ptr<Resource> cube;
    std::unique_ptr<Resource> lut;
    if (!expect(default_meta.find("texture_ktx") != std::string::npos &&
                    default_meta.find("srgb = false") != std::string::npos &&
                    resources.update_catalog(pipeline.catalog(),
                                             {{"content", fixture.root / "cache"}}) &&
                    test_support::read_resource(resources, cube_guid, cube) &&
                    test_support::read_resource(resources, lut_guid, lut) &&
                    engine::resource_detail::data<engine::TextureResource>(cube.get()) != nullptr &&
                    engine::resource_detail::data<engine::TextureResource>(lut.get()) != nullptr,
                "load HDR KTX resources through the runtime codec"))
    {
        return false;
    }
    const auto& data = *engine::resource_detail::data<engine::TextureResource>(cube.get());
    const auto& lut_data = *engine::resource_detail::data<engine::TextureResource>(lut.get());
    if (!expect(
            data.encoding == schema::TextureEncoding::native && data.cube_map &&
                data.format == schema::TextureFormat::rgba16f && !data.srgb && data.width == 4 &&
                data.height == 4 && data.mip_count == 3 && data.subresources.size() == 18 &&
                data.data.size() == (16 + 4 + 1) * 6 * 8 && !lut_data.cube_map &&
                lut_data.format == schema::TextureFormat::rg16f && lut_data.mip_count == 1 &&
                !lut_data.srgb,
            "retain all HDR faces, roughness mips and BRDF channel format without recompression") ||
        !expect(build(pipeline, fixture) && pipeline.last_build().imported == 0 &&
                    pipeline.last_build().reused == 2,
                "unchanged HDR textures reuse standard GUID artifacts"))
    {
        return false;
    }
    if (!services.prepare_builtins() || !services.load("reflection.ktx") ||
        !services.load("brdf.ktx"))
    {
        return false;
    }
    WorldSystem world(&services.loader);
    if (!expect(world.initialize({}), "initialize ordinary scene for material sampler checks"))
    {
        return false;
    }
    auto* scene = world.create_scene("Texture dimensions");
    auto node = scene ? scene->create_node("Mesh") : engine::Node{};
    auto mesh = node ? node.add_component<MeshRenderer>() : MeshRenderer{};
    if (!expect(mesh.valid(), "create material through ordinary MeshRenderer component"))
    {
        return false;
    }
    auto material = mesh.material();
    std::string_view bound;
    if (!expect(material.get_texture("baseColorTexture", bound), "read default 2D binding"))
    {
        return false;
    }
    const std::string original_binding(bound);
    if (!expect(!material.set_texture("baseColorTexture", "reflection.ktx") &&
                    material.get_texture("baseColorTexture", bound) && bound == original_binding,
                "ordinary 2D material sampler rejects a cubemap without changing its binding") ||
        !expect(material.set_texture("baseColorTexture", "brdf.ktx"),
                "ordinary material accepts valid 2D HDR KTX"))
    {
        return false;
    }
    const std::string definition =
        "shader = \"00000000-0000-4000-8000-000000000001\"\n[[textures]]\n"
        "name = \"baseColorTexture\"\ntexture = \"" +
        cube_guid + "\"\n";
    std::unique_ptr<Resource> invalid_material;
    std::unique_ptr<Resource> shader;
    std::unique_ptr<Resource> cube_dependency;
    if (!expect(
            write(fixture.root / "assets/cube.material", definition) &&
                write(fixture.root / "assets/cube.material.meta",
                      meta(material_guid, "material")) &&
                build(pipeline, fixture) &&
                resources.update_catalog(pipeline.catalog(),
                                         {{"content", fixture.root / "cache"}}) &&
                test_support::read_resource(resources, material_guid, invalid_material) &&
                test_support::read_resource(
                    resources,
                    engine::resource_detail::data<engine::MaterialResource>(invalid_material.get())
                        ->shader_guid,
                    shader) &&
                test_support::read_resource(resources, cube_guid, cube_dependency),
            "load authored material and direct dependencies independently"))
    {
        return false;
    }
    const std::vector<const Resource*> dependencies{shader.get(), cube_dependency.get()};
    if (!expect(!test_support::validate_dependencies(resources, *invalid_material, dependencies) &&
                    !material.set_type("cube.material") &&
                    material.get_texture("baseColorTexture", bound) && bound == "brdf.ktx",
                "material dependency validation and type replacement reject cubemap samplers"))
    {
        return false;
    }
    world.shutdown();
    auto invalid = data;
    invalid.cube_map = false;
    if (!expect(!TextureResourceCodec::validate(invalid), "reject mismatched cubemap metadata"))
    {
        return false;
    }
    invalid = data;
    invalid.srgb = true;
    if (!expect(!TextureResourceCodec::validate(invalid), "reject sRGB half-float KTX"))
    {
        return false;
    }
    invalid = data;
    invalid.format = schema::TextureFormat::rg16f;
    if (!expect(!TextureResourceCodec::validate(invalid), "reject mismatched HDR format"))
    {
        return false;
    }
    for (int change = 0; change < 4; ++change)
    {
        invalid = data;
        const auto first = invalid.subresources.front();
        if (change == 0)
        {
            invalid.subresources.pop_back();
        }
        if (change == 1)
        {
            invalid.subresources[1] = first;
        }
        if (change == 2)
        {
            invalid.subresources[0] = {0, 0, 1, first.size()};
        }
        if (change == 3)
        {
            invalid.subresources[0] = {0, 6, 0, first.size()};
        }
        if (!expect(!TextureResourceCodec::validate(invalid),
                    "reject incomplete, duplicate, overlapping and invalid face ranges"))
        {
            return false;
        }
    }
    invalid = data;
    invalid.data.pop_back();
    if (!expect(!TextureResourceCodec::validate(invalid), "reject truncated final face/mip"))
    {
        return false;
    }
    invalid = data;
    invalid.data.push_back(0);
    if (!expect(!TextureResourceCodec::validate(invalid),
                "reject trailing bytes outside KTX image"))
    {
        return false;
    }
    const auto stable_catalog = read(fixture.root / "cache/catalog.bin");
    const auto stable_texture = read(fixture.root / "cache/gen" / cube_guid);
    for (const auto* setting :
         {"compression=\"uastc\"\nsrgb=false", "compression=\"none\"\nsrgb=true",
          "compression=\"none\"\nsrgb=0", "compression=\"none\"\nsrgb=false\nformat=\"rg16f\"",
          "compression=\"none\"\nsrgb=false\nmipmaps=false"})
    {
        if (!expect(
                write(meta_path, meta(cube_guid, "texture_ktx") + "[texture]\n" + setting + "\n") &&
                    !pipeline.build_assets(fixture.root) &&
                    read(fixture.root / "cache/catalog.bin") == stable_catalog &&
                    read(fixture.root / "cache/gen" / cube_guid) == stable_texture,
                "invalid KTX meta preserves the published catalog and texture"))
        {
            return false;
        }
    }
    return expect(write(meta_path, default_meta), "restore KTX meta");
}

bool opaque_etc2_tests()
{
    schema::TextureDataT texture;
    texture.schema_version = 3;
    texture.path = "textures/test";
    texture.width = 4;
    texture.height = 4;
    texture.mip_count = 3;
    texture.encoding = schema::TextureEncoding::native;
    texture.format = schema::TextureFormat::etc2;
    std::vector<std::uint8_t> rgb;
    for (std::uint32_t mip = 0; mip < 3; ++mip)
    {
        texture.subresources.emplace_back(mip, 0, texture.data.size(), 16);
        texture.data.insert(texture.data.end(), {255, 0, 0, 0, 0, 0, 0, 0});
        rgb.insert(rgb.end(), 8, static_cast<std::uint8_t>(mip + 1));
        texture.data.insert(texture.data.end(), rgb.end() - 8, rgb.end());
    }
    auto masked = texture;
    masked.data[32] = 254;
    const auto masked_source = masked.data;
    engine::editor::asset_pipeline::compact_opaque_etc2(masked);
    engine::editor::asset_pipeline::compact_opaque_etc2(texture);
    return expect(masked.data == masked_source && masked.format == schema::TextureFormat::etc2,
                  "nonopaque texels in the smallest mip preserve every RGBA block") &&
           expect(texture.data == rgb && texture.format == schema::TextureFormat::etc2_rgb &&
                      texture.subresources[2].offset() == 16 &&
                      engine::TextureResourceCodec::validate(texture),
                  "opaque ETC2 retains the original RGB bits at every mip");
}

} // namespace

int main()
{
    return expect(atlas_tests(), "validate atlas bindings, pages and incremental import") &&
                   opaque_etc2_tests() && expect(tests(), "validate color texture import") &&
                   expect(dds_tests(), "validate DDS and LDR pixel transforms") &&
                   expect(additional_source_tests(), "validate HDR and other texture sources") &&
                   expect(ktx_tests(), "validate KTX import")
               ? 0
               : 1;
}
