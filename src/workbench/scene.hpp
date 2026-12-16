#pragma once

#include <wyrm/render3d.hpp>

#include <filesystem>
#include <memory>

namespace bitling::workbench {

struct ViewState;

// Owns the uploaded kit. Keep the renderer and its device alive for this view.
class SceneView {
public:
    SceneView(wyrm::render3d::Renderer& renderer, const std::filesystem::path& componentDir);
    ~SceneView();

    // The returned scene borrows this frame's draws until the next update.
    const wyrm::Scene& update(const ViewState& state);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling::workbench
