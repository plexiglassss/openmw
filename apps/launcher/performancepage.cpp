#include "performancepage.hpp"

#include <QCheckBox>
#include <QGroupBox>
#include <QLabel>
#include <QScrollArea>
#include <QVBoxLayout>

namespace Launcher
{
    PerformancePage::PerformancePage(QWidget* parent)
        : QWidget(parent)
    {
        setObjectName("PerformancePage");
        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        auto* scroll = new QScrollArea(this);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        outer->addWidget(scroll);
        auto* content = new QWidget(scroll);
        auto* page = new QVBoxLayout(content);
        scroll->setWidget(content);

        auto* intro = new QLabel(tr("Experimental rendering optimisations. Changes take effect when the game starts. "
                                    "Try one option at a time; performance gains depend on the scene and hardware."), content);
        intro->setWordWrap(true);
        page->addWidget(intro);

        auto makeGroup = [page, content](const QString& title) {
            auto* group = new QGroupBox(title, content);
            page->addWidget(group);
            auto* layout = new QVBoxLayout(group);
            layout->setSpacing(6);
            return layout;
        };

        auto* occlusion = makeGroup(tr("Software occlusion culling (MOC)"));
        addOption(occlusion, Option::Occlusion, "mocEnabled",
            tr("Enable occlusion culling"),
            tr("Avoids drawing objects completely hidden behind occluders. Exterior scenes only; requires an "
               "x86-64 build with MOC and no stereo rendering. CPU culling has a cost of its own."));
        addOption(occlusion, Option::Terrain, "mocTerrain",
            tr("Terrain occlusion"),
            tr("Uses the terrain heightmap to hide objects behind hills. Start with this option."));
        addOption(occlusion, Option::AsyncTerrain, "mocAsyncTerrain",
            tr("Asynchronous terrain occlusion"),
            tr("Rasterises the terrain occluder on a worker thread to reduce work on the rendering thread. "
               "Requires terrain occlusion."));
        addOption(occlusion, Option::Planes, "mocPlanes",
            tr("Building and wall occlusion"),
            tr("Uses flat, opaque building and wall surfaces to hide objects behind them. The first launch "
               "prepares a disk cache. Later launches check mesh contents and reuse unchanged geometry."));
        addOption(occlusion, Option::EarlyPlanes, "mocEarlyPlanes",
            tr("Early building occlusion"),
            tr("Prepares those faces before scene culling so they can hide objects processed earlier. "
               "Requires building and wall occlusion."));
        addOption(occlusion, Option::SupplementalMeshes, "mocSupplementalMeshes",
            tr("Supplemental mesh occlusion"),
            tr("Adds a limited number of other static mesh triangles to the early occluders. "
               "May improve coverage at additional CPU cost; requires early building occlusion."));
        addOption(occlusion, Option::PagedChunks, "mocPagedChunks",
            tr("Paged chunk occlusion"),
            tr("Tests groups of paged objects together and skips fully hidden chunks. "
               "Only effective when object paging is active."));
        addOption(occlusion, Option::CameraNearClip, "mocCameraNearClip",
            tr("Use camera near clipping distance"),
            tr("Matches the occlusion buffer to the camera's near clipping distance. "
               "Always effective when paged chunk occlusion is enabled; your saved preference is retained."));
        addOption(occlusion, Option::ShadowCasters, "mocShadowCasters",
            tr("Shadow caster occlusion"),
            tr("Skips sunlight shadow casters whose entire shadow is hidden from view. "
               "Requires terrain occlusion, game shadows and terrain shadows enabled at startup. "
               "Actors and doors still cast shadows."));

        auto* models = makeGroup(tr("Model rendering"));
        addOption(models, Option::VertexBuffers, "modelVertexBuffers",
            tr("Use vertex buffers (VBO)"),
            tr("Uses vertex buffers instead of display lists for eligible static model geometry. "
               "May reduce model preparation time on some graphics drivers. Independent of MOC; "
               "test separately for graphical issues or performance regressions."));

        auto* diagnostics = makeGroup(tr("Diagnostics"));
        addOption(diagnostics, Option::Diagnostics, "mocDiagnostics",
            tr("Log occlusion statistics"),
            tr("Writes occlusion counts and timings to openmw.log every few seconds. "
               "Enable for troubleshooting or benchmarks, not normal play."));
        addOption(diagnostics, Option::DebugOverlay, "mocDebugOverlay",
            tr("Show occlusion depth buffer"),
            tr("Displays the software occlusion depth buffer in the lower-left corner of the game. "
               "Useful for investigating missing geometry; leave off for normal play."));
        mStartupTiming = new QCheckBox(tr("Trace startup on next launch"), content);
        mStartupTiming->setObjectName("startupTimingNextLaunch");
        const QString startupDescription = tr("Adds --startup-timing to the next Play command, recording "
            "detailed startup timings in openmw.log. Not saved; normally off and independent of MOC.");
        mStartupTiming->setToolTip(startupDescription);
        mStartupTiming->setAccessibleDescription(startupDescription);
        diagnostics->addWidget(mStartupTiming);
        auto* startupHelp = new QLabel(startupDescription, content);
        startupHelp->setWordWrap(true);
        startupHelp->setIndent(22);
        diagnostics->addWidget(startupHelp);

        page->addStretch();
        for (auto* checkbox : mControls)
            connect(checkbox, &QCheckBox::toggled, this, &PerformancePage::updateDependencies);
        updateDependencies();
    }

    void PerformancePage::addOption(QVBoxLayout* layout, Option option, const char* name,
        const QString& title, const QString& description)
    {
        auto* checkbox = new QCheckBox(title, layout->parentWidget());
        checkbox->setObjectName(QString::fromLatin1(name));
        checkbox->setToolTip(description);
        checkbox->setAccessibleDescription(description);
        mControls[static_cast<std::size_t>(option)] = checkbox;
        layout->addWidget(checkbox);
        auto* help = new QLabel(description, layout->parentWidget());
        help->setWordWrap(true);
        help->setIndent(22);
        layout->addWidget(help);
    }

    QCheckBox& PerformancePage::control(Option option) const
    {
        return *mControls[static_cast<std::size_t>(option)];
    }

    void PerformancePage::updateDependencies()
    {
        const bool active = control(Option::Occlusion).isChecked();
        const bool terrain = active && control(Option::Terrain).isChecked();
        const bool planes = active && control(Option::Planes).isChecked();
        const bool early = planes && control(Option::EarlyPlanes).isChecked();

        // Disable editing of ineffective options, but do not change the stored preference.
        control(Option::Terrain).setEnabled(active);
        control(Option::AsyncTerrain).setEnabled(terrain);
        control(Option::Planes).setEnabled(active);
        control(Option::EarlyPlanes).setEnabled(planes);
        control(Option::SupplementalMeshes).setEnabled(early);
        control(Option::PagedChunks).setEnabled(active);
        control(Option::CameraNearClip).setEnabled(active && !control(Option::PagedChunks).isChecked());
        control(Option::ShadowCasters).setEnabled(terrain);
        control(Option::Diagnostics).setEnabled(active);
        control(Option::DebugOverlay).setEnabled(active);
    }

    QStringList PerformancePage::launchArguments() const
    {
        if (mStartupTiming->isChecked())
            return { QStringLiteral("--startup-timing") };
        return {};
    }
}
