#include "editor/asset_pipeline/asset_pipeline_system.hpp"
#include "file_text.hpp"
#include "plugins/editor/asset_build/asset_build_system.hpp"
#include "runtime/engine_config.hpp"
#include "runtime/resource/builtin_resources.hpp"
#include "runtime/resource/codecs/mesh_resource_codec.hpp"
#include "runtime/resource/mesh_render_data.hpp"
#include "runtime/resource/resource_system.hpp"
#include "runtime/schema/shader_generated.h"
#include "runtime/task/task_system.hpp"
#include "runtime/task/thread_system.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace
{

constexpr const char* material_guid = "6b7b2290-b0a9-4652-812a-67e526381a10";
constexpr const char* scene_guid = "6b7b2290-b0a9-4652-812a-67e526381a11";

bool expect(bool value, const char* message)
{
    if (!value)
    {
        std::fprintf(stderr, "asset build test: %s\n", message);
    }
    return value;
}

bool write(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << text;
    stream.close();
    return static_cast<bool>(stream);
}

std::string read(const std::filesystem::path& path)
{
    std::string text;
    if (!test_support::read_text(path, text))
    {
        return {};
    }
    return text;
}

std::string meta(const char* guid, const char* importer)
{
    return std::string("guid = \"") + guid + "\"\nimporter = \"" + importer +
           "\"\nmeta_version = 1\n";
}

std::string material(double roughness)
{
    return "shader = \"00000000-0000-4000-8000-000000000001\"\n"
           "[[parameters]]\nname = \"roughness\"\ntype = \"float\"\nvalue = " +
           std::to_string(roughness) + "\n";
}

std::string manifest(std::string storage_override = {}, std::string common_settings = {})
{
    return "[common]\noutput = \"cache/build/game\"\n" + common_settings +
           "[[common.items]]\nname = \"main\"\nstorage = \"package\"\n" + storage_override +
           "roots = [\"main.scene\"]\n"
           "[[common.items]]\nname = \"extra\"\nstorage = \"files\"\nroots = [\"message.txt\"]\n";
}

struct Fixture
{
    std::filesystem::path root;

    bool initialize()
    {
        std::error_code code;
        root = std::filesystem::temp_directory_path(code);
        if (code)
        {
            return false;
        }
        root = std::filesystem::canonical(root, code);
        if (code)
        {
            return false;
        }
        root /= "engine-resource-build-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        for (const char* directory : {"settings", "assets", "cache"})
        {
            std::filesystem::create_directories(root / directory, code);
            if (code)
            {
                return false;
            }
        }
        const auto assets = root / "assets";
        return write(root / "settings/editor-import.toml", "[common]\nimport_threads = 8\n") &&
               write(assets / "message.txt", "runtime data") &&
               write(assets / "unused.txt", "not selected") &&
               write(assets / "cube.material", material(0.4)) &&
               write(assets / "cube.material.meta", meta(material_guid, "material")) &&
               write(assets / "main.scene",
                     std::string("name = \"Build scene\"\nactive_camera = 1\n") +
                         "[[nodes]]\nid = 1\nname = \"Camera\"\n[[nodes.components]]\ntype = "
                         "\"transform\"\n"
                         "[[nodes.components]]\ntype = \"camera\"\n"
                         "[[nodes]]\nid = 2\nname = \"Cube\"\n[[nodes.components]]\ntype = "
                         "\"transform\"\n"
                         "[[nodes.components]]\ntype = \"mesh_renderer\"\nmesh = "
                         "\"00000000-0000-4000-8000-000000000005\"\nmaterial = \"" +
                         material_guid + "\"\n") &&
               write(assets / "main.scene.meta", meta(scene_guid, "scene")) &&
               write(root / "settings/editor-resource-build.toml", manifest());
    }

    ~Fixture() noexcept
    {
        std::error_code code;
        if (!root.empty())
        {
            std::filesystem::remove_all(root, code);
        }
    }
};

class StreamImporter final : public engine::editor::asset_pipeline::AssetImporter
{
public:
    std::string_view id() const noexcept override
    {
        return "test_stream";
    }
    engine::schema::AssetKind kind() const noexcept override
    {
        return engine::schema::AssetKind::source;
    }
    bool matches(const std::filesystem::path& source) const override
    {
        return source.extension() == ".stream";
    }
    bool scan_dependencies(engine::editor::asset_pipeline::ImportAsset& asset,
                           const engine::editor::asset_pipeline::ImportContext& context,
                           std::string&) const override
    {
        engine::Guid dependency;
        if (!context.identities.path_to_guid(read(asset.source), dependency))
        {
            return false;
        }
        asset.stream_dependencies = {dependency};
        return true;
    }
    bool convert(const engine::editor::asset_pipeline::ImportAsset& asset,
                 const engine::editor::asset_pipeline::ImportContext& context,
                 std::string&) const override
    {
        return write(context.output / asset.guid, read(asset.source));
    }
};

bool build(engine::plugins::asset_build::AssetBuildSystem& builder, const Fixture& fixture,
           const std::vector<std::string>& items, std::string_view target = {})
{
    if (!builder.build(fixture.root, "settings/editor-resource-build.toml", items, target))
    {
        std::fprintf(stderr, "resource build: %s\n", builder.last_error().c_str());
        return false;
    }
    return true;
}

bool check_mesh_storage(const engine::ResourceCatalog& catalog, const std::filesystem::path& output,
                        bool compressed)
{
    const auto* entry = catalog.find("00000000-0000-4000-8000-000000000005");
    engine::ByteBuffer plain, packed;
    if (!entry || !engine::builtin_resource_payload(entry->guid, plain) ||
        !engine::ResourceSystem::read_resource(catalog, {{"content", output}}, entry->guid, packed))
    {
        return false;
    }
    if (!compressed)
    {
        return packed == plain;
    }
    engine::MeshResourceCodec codec;
    std::unique_ptr<engine::Resource> original, decoded, invalid;
    std::string error;
    if (packed.size() >= plain.size() || !codec.decode(*entry, plain, original, error) ||
        !codec.decode(*entry, packed, decoded, error) || !codec.validate_data(*decoded, error) ||
        *engine::resource_detail::data<engine::MeshResource>(original.get()) !=
            *engine::resource_detail::data<engine::MeshResource>(decoded.get()))
    {
        return false;
    }
    packed.push_back(std::byte{0});
    if (codec.decode(*entry, packed, invalid, error) || invalid)
    {
        return false;
    }
    packed.resize(packed.size() - 2);
    return !codec.decode(*entry, packed, invalid, error) && !invalid;
}

bool test_baked_mesh_delivery(engine::plugins::asset_build::AssetBuildSystem& builder,
                              const Fixture& fixture)
{
    using namespace engine;
    constexpr auto guid = "6b7b2290-b0a9-4652-812a-67e526381a12";
    const auto settings = fixture.root / "settings/editor-resource-build.toml";
    const std::string item = "[[common.items]]\nname = \"draw\"\nstorage = \"package\"\n"
                             "storage_overrides = { android = \"files\" }\nroots = [\"draw.mesh\"]\n";
    const std::string common = "[common]\noutput = \"cache/build/draw\"\n";
    if (!write(fixture.root / "assets/draw.mesh",
               "vertices = [[0,0,0,0,0,1],[1,0,0,0,0,1],[0,1,0,0,0,1]]\nindices = [0,1,2]\n") ||
        !write(fixture.root / "assets/draw.mesh.meta", meta(guid, "mesh")) ||
        !write(settings, common + "mesh_render_data = \"source\"\n"
                                  "mesh_render_data_overrides = { android = \"baked\" }\n" +
                             item))
    {
        return false;
    }
    schema::MeshDataT source;
    const auto check = [&](std::string_view target, bool baked, bool zstd)
    {
        const auto output = fixture.root / "cache/build/draw";
        ResourceCatalog catalog;
        if (!build(builder, fixture, {"draw"}, target) || !ResourceSystem::read_catalog(output, catalog))
        {
            return false;
        }
        const auto* entry = catalog.find(guid);
        ByteBuffer payload;
        if (!entry || entry->location->path.starts_with("gen/") != (target == "android") ||
            !ResourceSystem::read_resource(catalog, {{"content", output}}, guid, payload) ||
            payload.size() < 4 || (payload[0] == std::byte{0x28} && payload[1] == std::byte{0xb5} &&
                                   payload[2] == std::byte{0x2f} && payload[3] == std::byte{0xfd}) != zstd)
        {
            return false;
        }
        MeshResourceCodec codec;
        std::unique_ptr<Resource> owner;
        std::string error;
        if (!codec.decode(*entry, payload, owner, error) || !codec.validate_data(*owner, error))
        {
            return false;
        }
        auto mesh = *resource_detail::data<MeshResource>(owner.get());
        if (!baked)
        {
            source = mesh;
            return !mesh.static_render;
        }
        schema::MeshStaticRenderDataT expected;
        if (!mesh.static_render || !mesh_storage::bake_static_render_data(source, expected) ||
            *mesh.static_render != expected)
        {
            return false;
        }
        mesh.static_render.reset();
        return mesh == source;
    };
    return expect(check("macos", false, false) && check("android", true, false),
                  "bake only the selected platform and keep original mesh streams") &&
           expect(write(settings, common + "mesh_render_data = \"baked\"\nmesh_storage = \"zstd\"\n" +
                                      item) && check("macos", true, true),
                  "packed Zstd mesh restores the exact baked attributes and topology") &&
           expect(write(settings, common + "mesh_render_data_overrides = { android = \"invalid\" }\n" +
                                      item) && !builder.build(fixture.root),
                  "invalid render data override fails even on another platform");
}

bool tests()
{
    Fixture fixture;
    if (!expect(fixture.initialize(), "create project fixture"))
    {
        return false;
    }
    engine::ThreadSystem threads;
    engine::TaskSystem tasks(threads, {"Editor", 4, engine::TaskPriority::low});
    engine::editor::AssetPipelineSystem pipeline(tasks);
    engine::plugins::asset_build::AssetBuildSystem builder(pipeline);
    const engine::EngineConfig config;
    if (!expect(!builder.initialize(config), "builder requires initialized borrowed pipeline") ||
        !expect(threads.initialize(config) && tasks.initialize(config) &&
                    pipeline.initialize(config) && builder.initialize(config),
                "initialize build systems") ||
        !expect(build(builder, fixture, {"main"}), "build one selected package"))
    {
        return false;
    }
    const auto output = fixture.root / "cache/build/game";
    const auto builtin_count = engine::builtin_resource_catalog().entries.size();
    engine::ResourceCatalog catalog;
    if (!expect(builder.last_build().resource_count == 2 + builtin_count &&
                    builder.last_build().package_count == 2 &&
                    builder.last_build().reused_package_count == 0,
                "project package contains its runtime closure and a separate builtin package") ||
        !expect(pipeline.catalog().entries.size() == 4,
                "editor catalog retains all source assets") ||
        !expect(engine::ResourceSystem::read_catalog(output, catalog), "read packed metadata"))
    {
        return false;
    }
    for (const auto& builtin : engine::builtin_resource_catalog().entries)
    {
        const auto* entry = catalog.find(builtin->guid);
        engine::ByteBuffer bytes;
        if (!expect(entry && entry->location && entry->path == builtin->path &&
                        entry->kind == builtin->kind &&
                        entry->dependencies == builtin->dependencies &&
                        entry->location->path.starts_with("packs/builtin-") &&
                        engine::ResourceSystem::read_resource(catalog, {{"content", output}},
                                                              builtin->guid, bytes) &&
                        !bytes.empty(),
                    "all builtin identities have independently validated external package data"))
        {
            return false;
        }
    }
    const auto* scene = catalog.find(scene_guid);
    const auto* material_entry = catalog.find(material_guid);
    if (!expect(scene && material_entry &&
                    scene->location->path == material_entry->location->path &&
                    scene->location->offset != material_entry->location->offset,
                "multiple entities use disjoint ranges in one package"))
    {
        return false;
    }
    engine::ByteBuffer payload;
    if (!expect(engine::ResourceSystem::read_resource(catalog, {{"content", output}}, scene_guid,
                                                      payload) &&
                    !payload.empty(),
                "runtime reads and validates a package member") ||
        !expect(scene->dependencies.size() == 2 && material_entry->dependencies.size() == 1,
                "builtin mesh and shader dependencies remain explicit"))
    {
        return false;
    }
    const auto first_revision = builder.last_build().revision;
    std::error_code code;
    const auto original_time = std::filesystem::last_write_time(output / "catalog.bin", code);
    if (!expect(!code && build(builder, fixture, {"main"}) &&
                    builder.last_build().reused_package_count == 2 &&
                    builder.last_build().revision == first_revision &&
                    std::filesystem::last_write_time(output / "catalog.bin", code) ==
                        original_time &&
                    !code,
                "unchanged build reuses whole package and preserves catalog timestamp") ||
        !expect(write(fixture.root / "assets/cube.material", material(0.7)) &&
                    build(builder, fixture, {"main"}) &&
                    builder.last_build().reused_package_count == 1 &&
                    builder.last_build().revision != first_revision,
                "changed project member rebuilds its package and reuses the builtin package"))
    {
        return false;
    }
    if (!expect(build(builder, fixture, {"main", "extra"}) &&
                    builder.last_build().resource_count == 3 + builtin_count &&
                    builder.last_build().package_count == 2 &&
                    engine::ResourceSystem::read_catalog(output, catalog),
                "multiple items share one catalog with mixed independent and packed entities"))
    {
        return false;
    }
    engine::Guid message;
    if (!expect(
            catalog.identities().path_to_guid("message.txt", message) &&
                catalog.find(message)->location->path == "gen/" + message &&
                std::filesystem::path(catalog.find(message)->location->path).extension().empty(),
            "independent output retains complete GUID filename without suffix"))
    {
        return false;
    }
    const auto packed_path = catalog.find(scene_guid)->location->path;
    if (!expect(write(output / packed_path, read(output / packed_path) + "unindexed") &&
                    build(builder, fixture, {"main", "extra"}) &&
                    builder.last_build().reused_package_count == 1,
                "unindexed project bytes force that package rebuild while builtins are reused"))
    {
        return false;
    }
    const auto host_platform = catalog.data().target_platform;
    const auto stable_catalog = read(output / "catalog.bin");
    const auto stable_package = read(output / packed_path);
    const auto stable_stats = builder.last_build().revision;
    if (!expect(!builder.build(fixture.root, "settings/editor-resource-build.toml",
                               std::vector<std::string>{"missing"}) &&
                    read(output / "catalog.bin") == stable_catalog &&
                    read(output / packed_path) == stable_package &&
                    builder.last_build().revision == stable_stats,
                "unknown item preserves prior publication") ||
        !expect(!builder.build(fixture.root, "settings/../editor-resource-build.toml"),
                "manifest traversal rejected") ||
        !expect(build(builder, fixture, {"main", "extra"}, "android") &&
                    engine::ResourceSystem::read_catalog(output, catalog) &&
                    catalog.data().target_platform == "android" &&
                    builder.last_build().reused_package_count == 0,
                "target platform participates in package reuse identity") ||
        !expect(write(fixture.root / "settings/editor-resource-build.toml",
                      manifest() +
                          "[[common.items]]\nname = \"conflict\"\nstorage = \"files\"\nroots = "
                          "[\"main.scene\"]\n") &&
                    !builder.build(fixture.root, "settings/editor-resource-build.toml"),
                "conflicting physical layouts rejected"))
    {
        return false;
    }
    const auto settings = fixture.root / "settings/editor-resource-build.toml";
    if (!expect(write(settings, manifest("storage_overrides = { android = \"files\" }\n",
                                         "mesh_storage_overrides = { android = \"zstd\" }\n")) &&
                    build(builder, fixture, {"main"}, "android") &&
                    engine::ResourceSystem::read_catalog(output, catalog) &&
                    catalog.find(scene_guid)->location->path == std::string("gen/") + scene_guid &&
                    catalog.find(material_guid)->location->path ==
                        std::string("gen/") + material_guid &&
                    builder.last_build().package_count == 1 &&
                    check_mesh_storage(catalog, output, true),
                "target storage override applies to the complete project dependency closure") ||
        !expect(build(builder, fixture, {"main"}) &&
                    engine::ResourceSystem::read_catalog(output, catalog) &&
                    catalog.data().target_platform == host_platform &&
                    check_mesh_storage(catalog, output, host_platform == "android") &&
                    catalog.find(scene_guid)->location->path.starts_with("packs/main-"),
                "another platform uses the default storage with the same manifest") ||
        !expect(write(settings,
                      manifest("storage_overrides = { " + host_platform + " = \"files\" }\n")) &&
                    build(builder, fixture, {"main"}) &&
                    engine::ResourceSystem::read_catalog(output, catalog) &&
                    catalog.find(scene_guid)->location->path == std::string("gen/") + scene_guid,
                "omitted target resolves to the host before applying storage overrides"))
    {
        return false;
    }
    const auto prior_revision = builder.last_build().revision;
    for (const auto* invalid :
         {"true", "{ unknown = \"files\" }", "{ android = false }", "{ android = \"invalid\" }"})
    {
        if (!expect(
                write(settings, manifest(std::string("storage_overrides = ") + invalid + "\n")) &&
                    !builder.build(fixture.root, {}, std::vector<std::string>{"extra"}) &&
                    builder.last_error().find("storage") != std::string::npos &&
                    builder.last_build().revision == prior_revision,
                "malformed overrides in an unselected item preserve the previous build"))
        {
            return false;
        }
    }
    if (!expect(write(fixture.root / "settings/editor-resource-build.toml",
                      "target_platform = \"android\"\n" + manifest()) &&
                    !builder.build(fixture.root, "settings/editor-resource-build.toml"),
                "removed manifest target field is rejected instead of read compatibly") ||
        !expect(write(fixture.root / "settings/editor-resource-build.toml", "") &&
                    builder.build(fixture.root),
                "an empty manifest selects every imported project resource"))
    {
        return false;
    }
    const auto default_output = builder.last_build().output_path;
    if (!expect(default_output ==
                        fixture.root / "cache/build" / pipeline.catalog().target_platform &&
                    builder.last_build().resource_count == 4 + builtin_count &&
                    engine::ResourceSystem::read_catalog(default_output, catalog),
                "default publication is isolated by target and contains all project resources") ||
        !expect(write(fixture.root / "settings/editor-resource-build.toml",
                      "[[common.items]]\nname = \"empty\"\nstorage = \"package\"\nroots = []\n") &&
                    builder.build(fixture.root) &&
                    builder.last_build().resource_count == builtin_count &&
                    builder.last_build().package_count == 1,
                "an explicit empty root list selects no project assets but retains builtins") ||
        !expect(write(fixture.root / "settings/editor-resource-build.toml",
                      "[[common.items]]\nname = \"baseline\"\nstorage = \"package\"\n"
                      "roots = [\"builtin://materials/default-pbr\"]\n") &&
                    builder.build(fixture.root) &&
                    builder.last_build().resource_count == builtin_count &&
                    builder.last_build().package_count == 1,
                "explicit builtin roots resolve through the catalog and share its baseline"))
    {
        return false;
    }
    if (!expect(write(fixture.root / "settings/editor-resource-build.toml",
                      "[[common.items]]\nname = \"incomplete\"\nstorage = \"files\"\n") &&
                    !builder.build(fixture.root),
                "missing roots does not silently become an empty project selection") ||
        !expect(
            write(fixture.root / "settings/editor-resource-build.toml",
                  "[[common.items]]\nname = \"builtin\"\nstorage = \"package\"\nroots = []\n") &&
                !builder.build(fixture.root),
            "project build items cannot claim the reserved builtin package name"))
    {
        return false;
    }
    std::filesystem::create_directories(fixture.root / "assets/project", code);
    engine::Guid folder_resource;
    engine::Guid unselected;
    if (!expect(
            !code && write(fixture.root / "assets/project/message.txt", "folder resource") &&
                write(fixture.root / "settings/editor-resource-build.toml",
                      "[[common.items]]\nname = \"folder\"\nstorage = \"files\"\n"
                      "roots = [\"project/message.txt\"]\n") &&
                builder.build(fixture.root) &&
                engine::ResourceSystem::read_catalog(default_output, catalog) &&
                catalog.identities().path_to_guid("project/message.txt", folder_resource) &&
                !catalog.identities().path_to_guid("message.txt", unselected) &&
                builder.last_build().resource_count == builtin_count + 1,
            "project is an ordinary asset folder and is never stripped as an identity prefix") ||
        !expect(builder.build(fixture.root, "settings/missing.toml") &&
                    builder.last_build().resource_count == builtin_count + 5,
                "a missing explicit manifest selects all imported project resources") ||
        !expect(
            std::filesystem::remove(fixture.root / "settings/editor-resource-build.toml", code) &&
                !code && builder.build(fixture.root) &&
                builder.last_build().resource_count == builtin_count + 5,
            "an absent default manifest selects all resources without compatibility lookup"))
    {
        return false;
    }
    std::unique_ptr<engine::editor::asset_pipeline::AssetImporter> stream_importer =
        std::make_unique<StreamImporter>();
    engine::Guid streamed_guid;
    engine::Guid index_guid;
    if (!expect(pipeline.add_importer(stream_importer), "register stream fixture importer") ||
        !write(fixture.root / "assets/world.stream", "message.txt") ||
        !write(fixture.root / "settings/editor-resource-build.toml",
               "[[common.items]]\nname = \"world\"\nstorage = \"package\"\n"
               "roots = [\"world.stream\"]\n") ||
        !build(builder, fixture, {"world"}) ||
        !engine::ResourceSystem::read_catalog(default_output, catalog) ||
        !catalog.identities().path_to_guid("world.stream", index_guid) ||
        !catalog.identities().path_to_guid("message.txt", streamed_guid) ||
        !expect(builder.last_build().resource_count == builtin_count + 2 &&
                    catalog.find(index_guid)->dependencies.empty() &&
                    catalog.find(index_guid)->stream_dependencies ==
                        std::vector<std::string>{streamed_guid},
                "export includes streamed resources without promoting them to eager dependencies"))
    {
        return false;
    }
    const auto stream_revision = builder.last_build().revision;
    if (!build(builder, fixture, {"world"}) ||
        !expect(
            builder.last_build().revision == stream_revision && pipeline.last_build().imported == 0,
            "stream references survive database reuse without invalidating unchanged exports") ||
        !write(fixture.root / "assets/world.stream", "unused.txt") ||
        !build(builder, fixture, {"world"}) ||
        !engine::ResourceSystem::read_catalog(default_output, catalog) ||
        !expect(builder.last_build().revision != stream_revision &&
                    catalog.find(streamed_guid) == nullptr &&
                    catalog.identities().path_to_guid("unused.txt", streamed_guid) &&
                    catalog.find(index_guid)->stream_dependencies ==
                        std::vector<std::string>{streamed_guid},
                "changing a stream reference updates the exported closure and revision"))
    {
        return false;
    }
    const bool baked_meshes_passed = test_baked_mesh_delivery(builder, fixture);
    builder.shutdown();
    builder.shutdown();
    pipeline.shutdown();
    return baked_meshes_passed;
}

bool web_tests()
{
    Fixture fixture;
    engine::ThreadSystem threads;
    engine::TaskSystem tasks(threads, {"Editor", 4, engine::TaskPriority::low});
    engine::editor::AssetPipelineSystem pipeline(tasks);
    engine::plugins::asset_build::AssetBuildSystem builder(pipeline);
    const engine::EngineConfig config;
    if (!fixture.initialize() || !threads.initialize(config) || !tasks.initialize(config) ||
        !pipeline.initialize(config) || !builder.initialize(config) ||
        !build(builder, fixture, {"main"}, "web"))
    {
        return false;
    }
    const auto output = fixture.root / "cache/build/game";
    engine::ResourceCatalog catalog;
    if (!engine::ResourceSystem::read_catalog(output, catalog))
    {
        return false;
    }
    const auto wgsl = [](const auto& bytes, std::string_view entry)
    {
        return !bytes.empty() &&
               std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())
                       .find(entry) != std::string_view::npos;
    };
    std::vector<std::uint8_t> pbr, water;
    for (const auto& entry : catalog.data().entries)
    {
        if (entry->kind != engine::schema::AssetKind::shader)
        {
            continue;
        }
        engine::ByteBuffer bytes;
        if (!engine::ResourceSystem::read_resource(catalog, {{"content", output}}, entry->guid,
                                                   bytes))
        {
            return false;
        }
        const auto shader = engine::schema::UnPackShaderData(bytes.data());
        if (!expect(wgsl(shader->vertex_code, "@vertex") &&
                        wgsl(shader->fragment_code, "@fragment") &&
                        (shader->instanced_vertex_code.empty() ||
                         wgsl(shader->instanced_vertex_code, "@vertex")) &&
                        (shader->surface_fragment_code.empty() ||
                         wgsl(shader->surface_fragment_code, "@fragment")),
                    "all exported builtin shader variants use the requested Web backend"))
        {
            return false;
        }
        if (entry->path == "builtin://shaders/pbr")
        {
            pbr = shader->fragment_code;
        }
        if (entry->path == "builtin://shaders/water")
        {
            water = shader->fragment_code;
        }
    }
    return expect(!pbr.empty() && !water.empty() && pbr != water,
                  "the exported water shader retains its implementation");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "--web")
    {
        return web_tests() ? 0 : 1;
    }
    if (argc != 1)
    {
        return 2;
    }
    return tests() ? 0 : 1;
}
