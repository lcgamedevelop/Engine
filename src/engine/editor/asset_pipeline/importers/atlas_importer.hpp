#pragma once

#include "editor/asset_pipeline/asset_importer.hpp"
#include "runtime/schema/atlas_generated.h"

namespace engine::editor::asset_pipeline
{
class AtlasImporter final : public AssetImporter
{
public:
    [[nodiscard]] schema::AssetKind kind() const noexcept override;
    [[nodiscard]] bool matches(const std::filesystem::path& source) const override;
    [[nodiscard]] bool discover(const ImportAsset& asset, std::vector<ImportSubresource>& output,
                                std::string& error) const override;
    [[nodiscard]] bool inspect_batch(const ImportContext& context, std::string& fingerprint,
                                     std::string& error) override;
    [[nodiscard]] bool scan_dependencies(ImportAsset& asset, const ImportContext& context,
                                         std::string& error) const override;
    [[nodiscard]] bool convert(const ImportAsset& asset, const ImportContext& context,
                               std::string& error) const override;

private:
    struct Layout
    {
        schema::AtlasDataT atlas;
        unsigned padding = 1;
    };
    // Discovery and dependency scanning are serial. Workers borrow the immutable batch snapshot.
    mutable std::map<std::filesystem::path, Layout> layouts_;
};
} // namespace engine::editor::asset_pipeline
