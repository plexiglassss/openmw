#include "graphicspage.hpp"

#include "sdlinit.hpp"

#include <components/files/configurationmanager.hpp>
#include <components/misc/display.hpp>
#include <components/settings/values.hpp>

#include <QMessageBox>
#include <QScreen>
#include <QTimer>

#include <chrono>

#include <SDL_video.h>

#include <array>

Launcher::GraphicsPage::GraphicsPage(const Files::ConfigurationManager& cfgMgr, QWidget* parent)
    : QWidget(parent)
    , mRendererStatusPath(cfgMgr.getLogPath() / "renderer.status")
{
    setObjectName("GraphicsPage");
    setupUi(this);
    rendererComboBox->setEnabled(false);
    rendererNotice->hide();
    rendererDeviceLabel->hide();
    rendererDeviceComboBox->hide();
    connect(rendererComboBox, qOverload<int>(&QComboBox::activated), this, [this](int) {
        mRendererChanged = true;
        updateDevices();
    });
    connect(
        rendererDeviceComboBox, qOverload<int>(&QComboBox::activated), this, [this](int) { mDeviceChanged = true; });

    // Set the maximum res we can set in windowed mode
    QRect res = getMaximumResolution();
    customWidthSpinBox->setMaximum(res.width());
    customHeightSpinBox->setMaximum(res.height());

    connect(windowModeComboBox, qOverload<int>(&QComboBox::currentIndexChanged), this,
        &GraphicsPage::slotFullScreenChanged);
    connect(standardRadioButton, &QRadioButton::toggled, this, &GraphicsPage::slotStandardToggled);
    connect(screenComboBox, qOverload<int>(&QComboBox::currentIndexChanged), this, &GraphicsPage::screenChanged);
    connect(framerateLimitCheckBox, &QCheckBox::toggled, this, &GraphicsPage::slotFramerateLimitToggled);
}

void Launcher::GraphicsPage::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (!mRendererReady)
    {
        updateRenderers();
    }
}

void Launcher::GraphicsPage::updateRenderers()
{
    if (mRendererReady)
        return;
    const auto requested = Settings::rendererForBuild(Settings::video().mRenderer);
    const auto status = Settings::readRendererStatus(mRendererStatusPath);
    const auto actual
        = status.mActual.empty() ? Settings::RendererEntry::OpenGL : Settings::readRendererEntry(status.mActual);
    const auto& future = Settings::entryProbe(requested, actual);
    if (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    {
        QTimer::singleShot(25, this, &GraphicsPage::updateRenderers);
        return;
    }
    mRendererReady = true;
    int selection = 0;
    bool requestedAvailable = false;
    std::string reason = status.mReason;
    if (reason.empty())
        reason = Settings::refusalReason(future.get(), requested);
    for (const auto& entry : future.get())
    {
        if (!entry.available())
            continue;
        const int index = rendererComboBox->count();
        rendererComboBox->addItem(
            QString::fromUtf8(Settings::rendererLabel(entry.mEntry).data()), static_cast<int>(entry.mEntry));
        if (entry.mEntry == requested)
        {
            selection = index;
            requestedAvailable = true;
        }
        else if (entry.mEntry == actual && !requestedAvailable)
            selection = index;
    }
    rendererComboBox->setCurrentIndex(selection);
    rendererComboBox->setEnabled(true);
    QString notice;
    if (!requestedAvailable || (!status.mActual.empty() && requested != actual))
    {
        const auto requestedLabel = QString::fromUtf8(Settings::rendererLabel(requested).data());
        if (status.mActual.empty())
            notice = tr("Requested: %1.").arg(requestedLabel);
        else
            notice = tr("Requested: %1. Last renderer: %2.")
                         .arg(requestedLabel, QString::fromUtf8(Settings::rendererLabel(actual).data()));
    }
    if (Settings::skipRenderer(status, requested))
        reason = tr("Previous renderer startup failed.").toStdString();
    else if (!requestedAvailable && reason.empty())
        reason = tr("Renderer unavailable.").toStdString();
    if (!reason.empty())
        notice += " " + QString::fromStdString(reason);
    rendererNotice->setText(notice.trimmed());
    rendererNotice->setVisible(!notice.trimmed().isEmpty());
    updateDevices();
}

void Launcher::GraphicsPage::updateDevices()
{
    const auto entry = static_cast<Settings::RendererEntry>(rendererComboBox->currentData().toInt());
    const int wanted
        = mDeviceChanged ? rendererDeviceComboBox->currentData().toInt() : Settings::video().mVulkanDevice.get();
    rendererDeviceComboBox->clear();
    rendererDeviceComboBox->addItem(tr("Automatic"), -1);
    for (const auto& support : Settings::entryProbe().get())
    {
        if (support.mEntry != entry)
            continue;
        for (const auto& device : support.mDevices)
        {
            if (!device.mMissing.empty())
                continue;
            rendererDeviceComboBox->addItem(QString::fromStdString(device.mName), device.mIndex);
            if (device.mIndex == wanted)
                rendererDeviceComboBox->setCurrentIndex(rendererDeviceComboBox->count() - 1);
        }
    }
    const bool multiple = rendererDeviceComboBox->count() > 2;
    rendererDeviceLabel->setVisible(multiple);
    rendererDeviceComboBox->setVisible(multiple);
}

bool Launcher::GraphicsPage::setupSDL()
{
    bool sdlConnectSuccessful = initSDL();
    if (!sdlConnectSuccessful)
    {
        return false;
    }

    int displays = SDL_GetNumVideoDisplays();

    if (displays < 0)
    {
        QMessageBox msgBox;
        msgBox.setWindowTitle(tr("Error receiving number of screens"));
        msgBox.setIcon(QMessageBox::Critical);
        msgBox.setStandardButtons(QMessageBox::Ok);
        msgBox.setText(
            tr("<br><b>SDL_GetNumVideoDisplays failed:</b><br><br>") + QString::fromUtf8(SDL_GetError()) + "<br>");
        msgBox.exec();
        return false;
    }

    screenComboBox->clear();
    mResolutionsPerScreen.clear();
    for (int i = 0; i < displays; i++)
    {
        mResolutionsPerScreen.append(getAvailableResolutions(i));
        screenComboBox->addItem(QString(tr("Screen ")) + QString::number(i + 1));
    }
    screenChanged(0);

    // Disconnect from SDL processes
    quitSDL();

    return true;
}

bool Launcher::GraphicsPage::loadSettings()
{
    if (!setupSDL())
        return false;

    // Visuals

    const int vsync = Settings::video().mVsyncMode;

    vSyncComboBox->setCurrentIndex(vsync);

    const Settings::WindowMode windowMode = Settings::video().mWindowMode;

    windowModeComboBox->setCurrentIndex(static_cast<int>(windowMode));
    handleWindowModeChange(windowMode);

    if (Settings::video().mWindowBorder)
        windowBorderCheckBox->setCheckState(Qt::Checked);

    // aaValue is the actual value (0, 1, 2, 4, 8, 16)
    const int aaValue = Settings::video().mAntialiasing;
    // aaIndex is the index into the allowed values in the pull down.
    const int aaIndex = antiAliasingComboBox->findText(QString::number(aaValue));
    if (aaIndex != -1)
        antiAliasingComboBox->setCurrentIndex(aaIndex);

    const int width = Settings::video().mResolutionX;
    const int height = Settings::video().mResolutionY;
    QString resolution = QString::number(width) + QString(" × ") + QString::number(height);
    screenComboBox->setCurrentIndex(Settings::video().mScreen);

    int resIndex = resolutionComboBox->findText(resolution, Qt::MatchStartsWith);

    if (resIndex != -1)
    {
        standardRadioButton->toggle();
        resolutionComboBox->setCurrentIndex(resIndex);
    }
    else
    {
        customRadioButton->toggle();
        customWidthSpinBox->setValue(width);
        customHeightSpinBox->setValue(height);
    }

    const float fpsLimit = Settings::video().mFramerateLimit;
    if (fpsLimit != 0)
    {
        framerateLimitCheckBox->setCheckState(Qt::Checked);
        framerateLimitSpinBox->setValue(fpsLimit);
    }

    return true;
}

void Launcher::GraphicsPage::saveSettings()
{
    if (mRendererChanged)
        Settings::video().mRenderer.set(static_cast<Settings::RendererEntry>(rendererComboBox->currentData().toInt()));
    if (mDeviceChanged)
        Settings::video().mVulkanDevice.set(rendererDeviceComboBox->currentData().toInt());
    // Visuals

    Settings::video().mVsyncMode.set(static_cast<SDLUtil::VSyncMode>(vSyncComboBox->currentIndex()));
    Settings::video().mWindowMode.set(static_cast<Settings::WindowMode>(windowModeComboBox->currentIndex()));
    Settings::video().mWindowBorder.set(windowBorderCheckBox->checkState() == Qt::Checked);
    Settings::video().mAntialiasing.set(antiAliasingComboBox->currentText().toInt());

    int cWidth = 0;
    int cHeight = 0;
    if (standardRadioButton->isChecked())
    {
        QRegularExpression resolutionRe("^(\\d+) × (\\d+)");
        QRegularExpressionMatch match = resolutionRe.match(resolutionComboBox->currentText().simplified());
        if (match.hasMatch())
        {
            cWidth = match.captured(1).toInt();
            cHeight = match.captured(2).toInt();
        }
    }
    else
    {
        cWidth = customWidthSpinBox->value();
        cHeight = customHeightSpinBox->value();
    }

    Settings::video().mResolutionX.set(cWidth);
    Settings::video().mResolutionY.set(cHeight);
    Settings::video().mScreen.set(screenComboBox->currentIndex());

    if (framerateLimitCheckBox->checkState() != Qt::Unchecked)
    {
        Settings::video().mFramerateLimit.set(framerateLimitSpinBox->value());
    }
    else if (Settings::video().mFramerateLimit != 0)
    {
        Settings::video().mFramerateLimit.set(0);
    }
}

QStringList Launcher::GraphicsPage::getAvailableResolutions(int screen)
{
    QStringList result;
    SDL_DisplayMode mode;
    int modeIndex, modes = SDL_GetNumDisplayModes(screen);

    if (modes < 0)
    {
        QMessageBox msgBox;
        msgBox.setWindowTitle(tr("Error receiving resolutions"));
        msgBox.setIcon(QMessageBox::Critical);
        msgBox.setStandardButtons(QMessageBox::Ok);
        msgBox.setText(
            tr("<br><b>SDL_GetNumDisplayModes failed:</b><br><br>") + QString::fromUtf8(SDL_GetError()) + "<br>");
        msgBox.exec();
        return result;
    }

    for (modeIndex = 0; modeIndex < modes; modeIndex++)
    {
        if (SDL_GetDisplayMode(screen, modeIndex, &mode) < 0)
        {
            QMessageBox msgBox;
            msgBox.setWindowTitle(tr("Error receiving resolutions"));
            msgBox.setIcon(QMessageBox::Critical);
            msgBox.setStandardButtons(QMessageBox::Ok);
            msgBox.setText(
                tr("<br><b>SDL_GetDisplayMode failed:</b><br><br>") + QString::fromUtf8(SDL_GetError()) + "<br>");
            msgBox.exec();
            return result;
        }

        auto str = Misc::getResolutionText(mode.w, mode.h);
        result.append(QString(str.c_str()));
    }

    result.removeDuplicates();
    return result;
}

QRect Launcher::GraphicsPage::getMaximumResolution()
{
    QRect max;

    for (QScreen* screen : QGuiApplication::screens())
    {
        QRect res = screen->geometry();
        if (res.width() > max.width())
            max.setWidth(res.width() * screen->devicePixelRatio());
        if (res.height() > max.height())
            max.setHeight(res.height() * screen->devicePixelRatio());
    }
    return max;
}

void Launcher::GraphicsPage::screenChanged(int screen)
{
    if (screen >= 0)
    {
        resolutionComboBox->clear();
        resolutionComboBox->addItems(mResolutionsPerScreen[screen]);
    }
}

void Launcher::GraphicsPage::slotFullScreenChanged(int mode)
{
    handleWindowModeChange(static_cast<Settings::WindowMode>(mode));
}

void Launcher::GraphicsPage::handleWindowModeChange(Settings::WindowMode mode)
{
    if (mode == Settings::WindowMode::Fullscreen || mode == Settings::WindowMode::WindowedFullscreen)
    {
        QString customSizeMessage = tr("Custom window size is available only in Windowed mode.");
        QString windowBorderMessage = tr("Window border is available only in Windowed mode.");

        standardRadioButton->toggle();
        customRadioButton->setEnabled(false);
        customWidthSpinBox->setEnabled(false);
        customHeightSpinBox->setEnabled(false);
        windowBorderCheckBox->setEnabled(false);
        windowBorderCheckBox->setToolTip(windowBorderMessage);
        customWidthSpinBox->setToolTip(customSizeMessage);
        customHeightSpinBox->setToolTip(customSizeMessage);
        customRadioButton->setToolTip(customSizeMessage);
    }

    if (mode == Settings::WindowMode::Fullscreen)
    {
        resolutionComboBox->setEnabled(true);
        resolutionComboBox->setToolTip("");
        standardRadioButton->setToolTip("");
    }
    else if (mode == Settings::WindowMode::WindowedFullscreen)
    {
        QString fullScreenMessage = tr("Windowed Fullscreen mode always uses the native display resolution.");

        resolutionComboBox->setEnabled(false);
        resolutionComboBox->setToolTip(fullScreenMessage);
        standardRadioButton->setToolTip(fullScreenMessage);

        // Assume that a first item is a native screen resolution
        resolutionComboBox->setCurrentIndex(0);
    }
    else
    {
        customRadioButton->setEnabled(true);
        customWidthSpinBox->setEnabled(true);
        customHeightSpinBox->setEnabled(true);
        windowBorderCheckBox->setEnabled(true);
        resolutionComboBox->setEnabled(true);
        resolutionComboBox->setToolTip("");
        standardRadioButton->setToolTip("");
        windowBorderCheckBox->setToolTip("");
        customWidthSpinBox->setToolTip("");
        customHeightSpinBox->setToolTip("");
        customRadioButton->setToolTip("");
    }
}

void Launcher::GraphicsPage::slotStandardToggled(bool checked)
{
    if (checked)
    {
        resolutionComboBox->setEnabled(true);
        customWidthSpinBox->setEnabled(false);
        customHeightSpinBox->setEnabled(false);
    }
    else
    {
        resolutionComboBox->setEnabled(false);
        customWidthSpinBox->setEnabled(true);
        customHeightSpinBox->setEnabled(true);
    }
}

void Launcher::GraphicsPage::slotFramerateLimitToggled(bool checked)
{
    framerateLimitSpinBox->setEnabled(checked);
}
