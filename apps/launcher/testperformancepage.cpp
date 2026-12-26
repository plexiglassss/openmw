#include "performancepage.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QScrollArea>
#include <QPixmap>

#include <cstdlib>
#include <iostream>

namespace
{
    void require(bool condition, const char* message)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << message << '\n';
            std::exit(EXIT_FAILURE);
        }
    }
}

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    using Page = Launcher::PerformancePage;
    using O = Page::Option;
    Page page;
    auto& master = page.control(O::Occlusion);
    auto& terrain = page.control(O::Terrain);
    auto& async = page.control(O::AsyncTerrain);
    auto& planes = page.control(O::Planes);
    auto& early = page.control(O::EarlyPlanes);
    auto& supplemental = page.control(O::SupplementalMeshes);
    auto& paged = page.control(O::PagedChunks);
    auto& nearClip = page.control(O::CameraNearClip);
    auto& shadows = page.control(O::ShadowCasters);
    auto& vbo = page.control(O::VertexBuffers);
    auto& diagnostics = page.control(O::Diagnostics);
    auto& overlay = page.control(O::DebugOverlay);
    auto* trace = page.findChild<QCheckBox*>("startupTimingNextLaunch");
    require(trace && !trace->isChecked() && page.launchArguments().isEmpty(), "startup trace default off");
    require(master.isEnabled() && vbo.isEnabled() && trace->isEnabled(), "independent controls available");
    // Simulate loading the shipped default preferences from settings.
    terrain.setChecked(true);
    async.setChecked(true);
    early.setChecked(true);
    nearClip.setChecked(true);
    require(!terrain.isEnabled() && !async.isEnabled() && !early.isEnabled() && !nearClip.isEnabled(),
        "master off greys dependent options without discarding preferences");
    require(terrain.isChecked() && async.isChecked() && early.isChecked() && nearClip.isChecked(),
        "loaded child preferences retained");

    master.click();
    require(terrain.isEnabled() && async.isEnabled() && planes.isEnabled() && shadows.isEnabled()
        && diagnostics.isEnabled() && overlay.isEnabled() && paged.isEnabled(), "master enables eligible controls");
    require(!early.isEnabled() && !supplemental.isEnabled(), "planes dependency");
    terrain.click();
    require(!async.isEnabled() && async.isChecked() && !shadows.isEnabled(), "terrain subdependencies");
    terrain.click();
    require(async.isEnabled() && async.isChecked() && shadows.isEnabled(), "terrain restore");
    planes.click();
    require(early.isEnabled() && supplemental.isEnabled(), "enabled early plane dependency");
    supplemental.click();
    early.click();
    require(!supplemental.isEnabled() && supplemental.isChecked(), "early planes preserve supplemental preference");
    early.click();
    require(supplemental.isEnabled() && supplemental.isChecked(), "re-enable supplemental");
    nearClip.click();
    require(!nearClip.isChecked(), "near clipping preference editable");
    paged.click();
    require(!nearClip.isEnabled() && !nearClip.isChecked(), "paged chunks force effective near clipping without rewriting preference");
    paged.click();
    require(nearClip.isEnabled() && !nearClip.isChecked(), "near clipping preference restored");
    vbo.click();
    diagnostics.click();
    overlay.click();
    shadows.click();
    master.click();
    require(vbo.isEnabled() && vbo.isChecked() && trace->isEnabled(), "VBO and startup trace independent of MOC");
    require(supplemental.isChecked() && diagnostics.isChecked() && overlay.isChecked() && shadows.isChecked(),
        "master disable preserves child settings");
    require(!supplemental.isEnabled() && !diagnostics.isEnabled() && !overlay.isEnabled() && !shadows.isEnabled(),
        "master disable greys advanced settings");
    require(page.launchArguments().isEmpty(), "persisted rendering settings do not enable startup tracing");
    trace->click();
    require(page.launchArguments() == QStringList{ QStringLiteral("--startup-timing") }, "one-shot launch argument");
    Page reopened;
    require(reopened.launchArguments().isEmpty(), "new launcher session starts without tracing");
    trace->click();
    require(page.launchArguments().isEmpty(), "uncheck removes startup argument");
    for (std::size_t i = 0; i < static_cast<std::size_t>(O::Count); ++i)
    {
        auto& check = page.control(static_cast<O>(i));
        require(!check.objectName().isEmpty() && !check.text().isEmpty() && !check.toolTip().isEmpty()
            && check.accessibleDescription() == check.toolTip(), "every persistent option has translated description");
    }
    page.resize(741, 524);
    page.show();
    app.processEvents();
    auto* scroll = page.findChild<QScrollArea*>();
    require(scroll && scroll->widgetResizable(), "scrollable performance page");
    if (argc > 1)
        require(page.grab().save(QString::fromLocal8Bit(argv[1])), "capture real rendered launcher tab");
    std::cout << "PASS: actual Qt performance widgets, dependency transitions, preserved choices, "
                 "descriptions and session-only startup arguments\n";
    return EXIT_SUCCESS;
}
