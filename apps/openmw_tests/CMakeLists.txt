include_directories(SYSTEM ${GTEST_INCLUDE_DIRS})
include_directories(SYSTEM ${GMOCK_INCLUDE_DIRS})

file(GLOB UNITTEST_SRC_FILES
    main.cpp

    options.cpp
    mwstate/testsavepublication.cpp

    mwworld/teststore.cpp
    mwworld/testcelllookup.cpp
    mwworld/testcellref.cpp
    mwworld/testduration.cpp
    mwworld/testtimestamp.cpp
    mwworld/testptr.cpp
    mwworld/testlocalscripts.cpp
    mwworld/testpostponedphysics.cpp
    mwworld/testweather.cpp
    mwworld/testpositioncellgrid.cpp
    mwworld/testpreloaddependencies.cpp
    mwworld/testpreloadplans.cpp

    mwdialogue/testkeywordsearch.cpp

    mwmechanics/testlevelledlist.cpp
    mwmechanics/testmagiceffectaccounting.cpp

    mwrender/testlocationrenderingprofiles.cpp
    mwrender/testnegativelighttracking.cpp
    mwrender/testcellobjectindex.cpp
    mwrender/testsavedglobalmap.cpp

    mwgui/drawframe.cpp
    mwgui/loadingscreen.cpp
    mwgui/tooltips.cpp
    mwgui/weightedsearch.cpp
    mwgui/test_journaltypography.cpp
    mwgui/testdialogueformatting.cpp
    mwgui/testdialoguecolourcontrols.cpp
    mwgui/testmessageboxstate.cpp
    mwgui/testmessagepositioncontrols.cpp
    mwgui/testtraveltooltipdata.cpp
    mwgui/testsmartmap.cpp
    mwgui/testresttime.cpp
    mwgui/testcontinuegame.cpp
    mwgui/testmainmenubutton.cpp
    mwgui/testluauilayout.cpp

    mwlua/testmodkeybindings.cpp
    mwlua/testobjectcache.cpp
    mwlua/testmwscriptbindings.cpp
    mwlua/testmagicbindings.cpp
    mwlua/testnativequeryservice.cpp
    mwlua/testspatialdistance.cpp
    mwlua/testpositionsnapshots.cpp
    mwworld/testarrivalcancellation.cpp
    mwlua/testparallelqueries.cpp
    mwlua/testvfsiterators.cpp

    mwrender/testattachmentpolicy.cpp
    mwrender/testcapture.cpp
    mwrender/testgpuscenekeys.cpp
    mwrender/testgpuresidency.cpp
    mwrender/testgpumeshpool.cpp
    mwrender/testgpunightday.cpp
    mwrender/testgroundcover.cpp
    mwrender/testrendererswitch.cpp

    mwscript/testscripts.cpp

    mwsound/testheadcache.cpp
    mwsound/testwarmqueue.cpp
)

if (OPENMW_USE_VULKAN)
    list(APPEND UNITTEST_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/gpuscenevkfixture.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkcapture.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkcontrollers.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkcull.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkdebug.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkdepth.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkfog.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkframes.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkgui.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevklayers.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevklights.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevklocalshadows.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkmaterials.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkmsaa.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkocclusion.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkparticles.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkpost.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkshadows.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkskinning.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkviews.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkwater.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testgpuscenevkweather.cpp
        ${CMAKE_SOURCE_DIR}/apps/components_tests/shader/shadertemplates.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testframedump.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testframepacing.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testpipelinetable.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testmaterialcatalog.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testblockrecord.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mwrender/testrendererstart.cpp)
endif()

if (MSVC)
    # these TUs take a lot of memory for codegen
    # in CI, they often go over the 8GB memory limit if another cl.exe is running at the same time
    # this option (make sure you're not looking at the docs for the identically-named linker option) stops four codegen threads being spun off
    # it hurts build time ~33% to enable this unnecessarily, though, so target it to the hungriest boys
    set_source_files_properties(
        mwworld/teststore.cpp
        PROPERTIES
        COMPILE_OPTIONS /cgthreads1
    )
endif()

source_group(apps\\openmw-tests FILES ${UNITTEST_SRC_FILES})

openmw_add_executable(openmw-tests ${UNITTEST_SRC_FILES})

target_link_libraries(openmw-tests
    GTest::GTest
    GMock::GMock
    openmw-lib
)

# Fix for not visible pthreads functions for linker with glibc 2.15
if (UNIX AND NOT APPLE)
    target_link_libraries(openmw-tests ${CMAKE_THREAD_LIBS_INIT})
endif()

if (WIN32)
    target_sources(openmw-tests PRIVATE ${CMAKE_SOURCE_DIR}/files/windows/other-apps.manifest)
endif()

if (BUILD_WITH_CODE_COVERAGE)
    target_compile_options(openmw-tests PRIVATE --coverage)
    target_link_libraries(openmw-tests gcov)
endif()

target_compile_definitions(openmw-tests
    PRIVATE OPENMW_DATA_DIR=u8"${CMAKE_CURRENT_BINARY_DIR}/data"
            OPENMW_PROJECT_SOURCE_DIR=u8"${PROJECT_SOURCE_DIR}")

# Execute the same real widget fixtures before the full engine LTO link.
# This target has no game/component-library dependency and is not installed.
openmw_add_executable(openmw-controls-tests EXCLUDE_FROM_ALL
    controls-test-main.cpp
    mwgui/testdialoguecolourcontrols.cpp
    mwgui/testmessagepositioncontrols.cpp
    mwgui/testtraveltooltipdata.cpp
    mwgui/testsmartmap.cpp
    ../openmw/mwgui/mapiconcontrols.cpp
    ../openmw/mwgui/dialoguecolourcontrols.cpp
    ../openmw/mwgui/smartmapcontrols.cpp
    ../openmw/mwgui/settingscategories.cpp
    ../openmw/mwgui/messagepositioncontrols.cpp
    ../openmw/mwgui/tooltipcontrols.cpp
    ../openmw/mwgui/traveltooltipdata.cpp
    ../openmw/mwgui/traveltooltipview.cpp
    ../openmw/mwgui/resourceskin.cpp
    ${PROJECT_SOURCE_DIR}/components/mapmarkers/classification.cpp
    ${PROJECT_SOURCE_DIR}/components/widgets/windowcaption.cpp
)
target_link_libraries(openmw-controls-tests GTest::GTest ${MyGUI_LIBRARIES})
# Match the MyGUI ABI definition normally inherited through components.
target_compile_definitions(openmw-controls-tests
    PRIVATE OPENMW_CONTROLS_STANDALONE=1 OPENMW_PROJECT_SOURCE_DIR=u8"${PROJECT_SOURCE_DIR}"
            MYGUI_DONT_USE_OBSOLETE=ON)
if (WIN32)
    target_sources(openmw-controls-tests PRIVATE ${CMAKE_SOURCE_DIR}/files/windows/other-apps.manifest)
endif()

if (MSVC AND PRECOMPILE_HEADERS_WITH_MSVC)
    target_precompile_headers(openmw-tests PRIVATE
        <boost/program_options/options_description.hpp>

        <gtest/gtest.h>

        <sol/sol.hpp>

        <algorithm>
        <filesystem>
        <fstream>
        <functional>
        <memory>
        <string>
        <vector>
    )
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if (TARGET openmw)
        set_target_properties(openmw PROPERTIES ENABLE_EXPORTS ON)
    endif()
    add_library(openmw-settings-events MODULE ${PROJECT_SOURCE_DIR}/CI/input/settings.cpp)
    set_target_properties(openmw-settings-events PROPERTIES DEBUG_POSTFIX "" RELWITHDEBINFO_POSTFIX "")
    target_compile_definitions(openmw-settings-events PRIVATE $<$<BOOL:${OPENMW_USE_VULKAN}>:OPENMW_USE_VULKAN> MYGUI_DONT_USE_OBSOLETE=ON)
    target_link_libraries(openmw-settings-events PRIVATE SDL2::SDL2 ${MyGUI_LIBRARIES} ${CMAKE_DL_LIBS})
    add_library(openmw-input-events MODULE ${PROJECT_SOURCE_DIR}/CI/input/events.cpp)
    set_target_properties(openmw-input-events PROPERTIES DEBUG_POSTFIX "" RELWITHDEBINFO_POSTFIX "")
    target_link_libraries(openmw-input-events PRIVATE SDL2::SDL2 ${CMAKE_DL_LIBS})
    add_library(openmw-renderer-gl-probe MODULE ${PROJECT_SOURCE_DIR}/CI/rendererglprobe.cpp)
    set_target_properties(openmw-renderer-gl-probe PROPERTIES DEBUG_POSTFIX "" RELWITHDEBINFO_POSTFIX "")
    target_link_libraries(openmw-renderer-gl-probe PRIVATE SDL2::SDL2 ${CMAKE_DL_LIBS})

    if (OPENMW_USE_VULKAN)
        add_library(openmw-buffer-failure MODULE ${PROJECT_SOURCE_DIR}/CI/bufferfailure.cpp)
        set_target_properties(openmw-buffer-failure PROPERTIES DEBUG_POSTFIX "" RELWITHDEBINFO_POSTFIX "")
        target_link_libraries(openmw-buffer-failure PRIVATE Vulkan::Vulkan ${CMAKE_DL_LIBS})
    endif()

    add_library(openmw-context-failure MODULE ${PROJECT_SOURCE_DIR}/CI/renderer_switch/context.cpp)
    set_target_properties(openmw-context-failure PROPERTIES DEBUG_POSTFIX "" RELWITHDEBINFO_POSTFIX "")
    target_link_libraries(openmw-context-failure PRIVATE SDL2::SDL2 ${CMAKE_DL_LIBS})
endif()
