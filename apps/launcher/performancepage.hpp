#ifndef OPENMW_LAUNCHER_PERFORMANCEPAGE_HPP
#define OPENMW_LAUNCHER_PERFORMANCEPAGE_HPP

#include <QWidget>
#include <QStringList>

#include <array>
#include <cstddef>

class QCheckBox;
class QVBoxLayout;

namespace Launcher
{
    // A launcher-only view. Persistent settings are read/written by SettingsPage,
    // using the same typed Settings values as the game.
    class PerformancePage : public QWidget
    {
        Q_OBJECT

    public:
        enum class Option : std::size_t
        {
            Occlusion, Terrain, AsyncTerrain, Planes, EarlyPlanes, SupplementalMeshes,
            PagedChunks, CameraNearClip, ShadowCasters, VertexBuffers, Diagnostics, DebugOverlay, Count
        };

        explicit PerformancePage(QWidget* parent = nullptr);
        QCheckBox& control(Option option) const;
        QStringList launchArguments() const;

    private:
        void addOption(QVBoxLayout* layout, Option option, const char* name,
            const QString& title, const QString& description);
        void updateDependencies();

        std::array<QCheckBox*, static_cast<std::size_t>(Option::Count)> mControls{};
        QCheckBox* mStartupTiming = nullptr;
    };
}

#endif
