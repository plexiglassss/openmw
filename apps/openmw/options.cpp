#include "options.hpp"

#include <components/fallback/validate.hpp>
#include <components/files/configurationmanager.hpp>
#include <components/misc/rng.hpp>

namespace
{
    namespace bpo = boost::program_options;
    typedef std::vector<std::string> StringsVector;
}

namespace OpenMW
{
    bpo::options_description makeOptionsDescription()
    {
        bpo::options_description desc("Syntax: openmw <options>\nAllowed options");
        Files::ConfigurationManager::addCommonOptions(desc);

        auto addOption = desc.add_options();
        addOption("help", "print help message");
        addOption("version", "print version information and quit");

        addOption("data",
            bpo::value<Files::MaybeQuotedPathContainer>()
                ->default_value(Files::MaybeQuotedPathContainer(), "data")
                ->multitoken()
                ->composing(),
            "set data directories (later directories have higher priority)");

        addOption("data-local", bpo::value<Files::MaybeQuotedPath>()->default_value(Files::MaybeQuotedPath(), ""),
            "set local data directory (highest priority)");

        addOption("fallback-archive",
            bpo::value<StringsVector>()->default_value(StringsVector(), "fallback-archive")->multitoken()->composing(),
            "set fallback BSA archives (later archives have higher priority)");

        addOption("start", bpo::value<std::string>()->default_value(""), "set initial cell");

        addOption("content", bpo::value<StringsVector>()->default_value(StringsVector(), "")->multitoken()->composing(),
            "content file(s): esm/esp, or omwgame/omwaddon/omwscripts");

        addOption("groundcover",
            bpo::value<StringsVector>()->default_value(StringsVector(), "")->multitoken()->composing(),
            "groundcover content file(s): esm/esp, or omwgame/omwaddon");

        addOption("no-sound", bpo::value<bool>()->implicit_value(true)->default_value(false), "disable all sounds");

        addOption("script-all", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "compile all scripts (excluding dialogue scripts) at startup");

        addOption("script-all-dialogue", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "compile all dialogue scripts at startup");

        addOption("script-console", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "enable console-only script functionality");

        addOption("script-run", bpo::value<std::string>()->default_value(""),
            "select a file containing a list of console commands that is executed on startup");

        addOption("script-warn", bpo::value<int>()->implicit_value(1)->default_value(1),
            "handling of warnings when compiling scripts\n"
            "\t0 - ignore warnings\n"
            "\t1 - show warnings but consider script as correctly compiled anyway\n"
            "\t2 - treat warnings as errors");

        addOption("load-savegame", bpo::value<Files::MaybeQuotedPath>()->default_value(Files::MaybeQuotedPath(), ""),
            "load a save game file on game startup (specify an absolute filename or a filename relative to the current "
            "working directory)");

        addOption("skip-menu", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "skip main menu on game startup");

        addOption("new-game", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "run new game sequence (ignored if skip-menu=0)");

        addOption("encoding", bpo::value<std::string>()->default_value("win1252"),
            "Character encoding used in OpenMW game messages:\n"
            "\n\twin1250 - Central and Eastern European such as Polish, Czech, Slovak, Hungarian, Slovene, Bosnian, "
            "Croatian, Serbian (Latin script), Romanian and Albanian languages\n"
            "\n\twin1251 - Cyrillic alphabet such as Russian, Bulgarian, Serbian Cyrillic and other languages\n"
            "\n\twin1252 - Western European (Latin) alphabet, used by default");

        addOption("fallback",
            bpo::value<Fallback::FallbackMap>()->default_value(Fallback::FallbackMap(), "")->multitoken()->composing(),
            "fallback values");

        addOption("no-grab", bpo::value<bool>()->implicit_value(true)->default_value(false), "Don't grab mouse cursor");

        addOption("export-fonts", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "Export Morrowind .fnt fonts to PNG image and XML file in current directory");

        addOption("activate-dist", bpo::value<int>()->default_value(-1), "activation distance override");

        addOption("random-seed", bpo::value<unsigned int>()->default_value(Misc::Rng::generateDefaultSeed()),
            "seed value for random number generator");

        addOption("snapshot-at-frame", bpo::value<unsigned>()->default_value(0),
            "write a diagnostics snapshot on the given frame");

        addOption("trace-seconds", bpo::value<double>()->default_value(0),
            "record a diagnostics trace of the given length in seconds");

        addOption("trace-at-frame", bpo::value<unsigned>()->default_value(0),
            "start the diagnostics trace on the given frame");

        addOption("trace-deltas", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "record visibility changes in the diagnostics trace");

        addOption("capture-dir", bpo::value<Files::MaybeQuotedPath>()->default_value(Files::MaybeQuotedPath(), ""),
            "write diagnostics captures to this directory");

        addOption(
            "capture-note", bpo::value<std::string>()->default_value(""), "note written into the diagnostics capture");

        addOption("capture-quality", bpo::value<std::string>()->default_value("user"),
            "diagnostics capture quality: user, or dev for lossless images");

        addOption("capture-gui", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "add a capture image with the GUI over the frame");

        addOption("exit-after-capture", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "quit once the diagnostics capture is written");

        addOption("dump-frames", bpo::value<Files::MaybeQuotedPath>()->default_value(Files::MaybeQuotedPath(), ""),
            "write presented frames as numbered images into this directory");

        addOption("dump-frames-rate", bpo::value<double>()->default_value(60), "frames a second the dump takes");

        addOption("dump-frames-seconds", bpo::value<double>()->default_value(0),
            "stop the frame dump after this many seconds");

        addOption("dump-frames-quality", bpo::value<int>()->default_value(0),
            "frame dump quality: 0 writes png, 1 to 100 jpeg");

        addOption("dump-frames-gui", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "frame dump shows the GUI");

        addOption("renderer", bpo::value<std::string>()->default_value(""),
            "renderer: opengl, vulkan 1.4, vulkan 1.3, vulkan 1.2");

        addOption(
            "headless", bpo::value<bool>()->implicit_value(true)->default_value(false), "render without a window");

        addOption("vulkan-validation", bpo::value<std::string>()->implicit_value("core")->default_value(""),
            "Vulkan validation modes, a comma list: core, sync, gpu");

        addOption("vulkan-profile", bpo::value<Files::MaybeQuotedPath>()->default_value(Files::MaybeQuotedPath(), ""),
            "report the device from this Vulkan Profiles layer file");

        addOption("full-diagnostics", bpo::value<bool>()->implicit_value(true)->default_value(false),
            "record costly diagnostics for bug reports, GPU breadcrumbs included");

        return desc;
    }
}
