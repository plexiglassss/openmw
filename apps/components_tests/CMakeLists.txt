include_directories(SYSTEM ${GTEST_INCLUDE_DIRS})
include_directories(SYSTEM ${GMOCK_INCLUDE_DIRS})

file(GLOB UNITTEST_SRC_FILES
    main.cpp
    loadinglistener/asynclistener.cpp
    sceneutil/testworkqueue.cpp
    sceneutil/teststreamingbatch.cpp
    sceneutil/testselectionrevision.cpp
    sceneutil/testasyncpreparation.cpp
    sceneutil/testcompilepriority.cpp
    sceneutil/testgpuskinning.cpp
    sceneutil/testinstancepreparation.cpp
    sceneutil/testrigattachment.cpp
    resource/testboundedcache.cpp
        resource/testactorpreparation.cpp
    terrain/testpagingray.cpp
    terrain/testrayacceleration.cpp
    terrain/testscenerycoverage.cpp
    terrain/testpreloadprediction.cpp
    terrain/testvertexpreparation.cpp

    esm/testfixedstring.cpp
    esm/testrefid.cpp
    esm/variant.cpp

    lua/testasync.cpp
    lua/testarrivalconfiguration.cpp
    lua/testcellpackages.cpp
    lua/testconfiguration.cpp
    lua/testinputactions.cpp
    lua/testl10n.cpp
    lua/testlua.cpp
    lua/testscriptcache.cpp
    lua/testscriptscontainer.cpp
    lua/testserialization.cpp
    lua/teststorage.cpp
    lua/testuicontent.cpp
    lua/testutilpackage.cpp
    lua/testyaml.cpp

    mapmarkers/testclassification.cpp
    mapmarkers/testicons.cpp
    mapmarkers/testspatialindex.cpp

    misc/compression.cpp
    misc/hotcold.cpp
    misc/progressreporter.cpp
    misc/testbindingcapture.cpp
    misc/testdialoguetext.cpp
    misc/testendianness.cpp
    misc/testmathutil.cpp
    misc/testnativejobpool.cpp
    lua/testpureworker.cpp
    misc/testresourcehelpers.cpp
    misc/testspreadrelease.cpp
    misc/teststringops.cpp

    myguiplatform/guibatch.cpp

    nifloader/testbulletnifloader.cpp

    debug/debuglog.cpp

    diagnostics/blackbox.cpp
    diagnostics/capturewriter.cpp
    diagnostics/crasharena.cpp
    diagnostics/identity.cpp
    diagnostics/inflight.cpp
    diagnostics/json.cpp
    diagnostics/messagelog.cpp
    diagnostics/pngtext.cpp
    diagnostics/scope.cpp
    diagnostics/tracerecorder.cpp
    diagnostics/tracevideo.cpp
    diagnostics/watermark.cpp

    detournavigator/navigator.cpp
    detournavigator/settingsutils.cpp
    detournavigator/recastmeshbuilder.cpp
    detournavigator/gettilespositions.cpp
    detournavigator/recastmeshobject.cpp
    detournavigator/navmeshtilescache.cpp
    detournavigator/tilecachedrecastmeshmanager.cpp
    detournavigator/navmeshdb.cpp
    detournavigator/serialization.cpp
    detournavigator/asyncnavmeshupdater.cpp

    serialization/binaryreader.cpp
    serialization/binarywriter.cpp
    serialization/sizeaccumulator.cpp
    serialization/integration.cpp

    settings/parser.cpp
    settings/shadermanager.cpp
    settings/testvalues.cpp

    shader/aerialperspective.cpp
    shader/fogvolume.cpp
    shader/instancedprogram.cpp
    shader/parsedefines.cpp
    shader/parsefors.cpp
    shader/parselinks.cpp
    shader/shaderdump.cpp
    shader/shadermanager.cpp
    shader/shadertemplates.cpp
    shader/shadervisitor.cpp
    shader/sunpenumbra.cpp

    sqlite3/db.cpp
    sqlite3/request.cpp
    sqlite3/statement.cpp
    sqlite3/transaction.cpp

    esmloader/load.cpp
    esmloader/esmdata.cpp
    esmloader/record.cpp

    files/conversiontests.cpp
    files/hash.cpp

    toutf8/toutf8.cpp

    esm4/includes.cpp

    fx/lexer.cpp
    fx/technique.cpp
    fx/passheader.cpp
    fx/dialect.cpp

    esm3/readerscache.cpp
    esm3/testsaveload.cpp
    esm3/testesmwriter.cpp
    esm3/testaitargetmapping.cpp
    esm3/testinfoorder.cpp
    esm3/testcstringids.cpp
    esm3/testlocationmarkers.cpp
    esm3/testdungeonstates.cpp

    nifosg/testcontroller.cpp
    nifosg/testnifloader.cpp

    esmterrain/testgridsampling.cpp

    resource/testmultiobjectcache.cpp
    resource/testobjectcache.cpp
    resource/testcollisioninstancecache.cpp
    resource/testcollisionpreparation.cpp
    resource/testsceneinstancecache.cpp
    resource/testresourcesystem.cpp
    resource/testpagedmodelpreparation.cpp
    resource/testtownpreparation.cpp

    vfs/testdirectorycomponent.cpp
    resource/testimagemanager.cpp
    resource/teststatsoverlay.cpp
    vfs/testmanager.cpp
    vfs/testpathutil.cpp

    sceneutil/clusteredlighting.cpp
    sceneutil/cullsafeboundsvisitor.cpp
    sceneutil/farshadow.cpp
    sceneutil/geometrybatch.cpp
    sceneutil/glextensions.cpp
    sceneutil/lightmanager.cpp
    sceneutil/lightutil.cpp
    sceneutil/localshadows.cpp
    sceneutil/worldshadows.cpp
    sceneutil/workqueue.cpp
    sceneutil/osgacontroller.cpp
    sceneutil/userdata.cpp
    sceneutil/testvisualraybatch.cpp
    sceneutil/particlesystem.cpp
    sceneutil/riggeometry.cpp
    sceneutil/shadow.cpp
    sceneutil/visitor.cpp

    terrain/testchunkmanager.cpp
    terrain/testdetailfade.cpp
    terrain/testhorizon.cpp
    terrain/testmorph.cpp
    terrain/testpreloadpool.cpp
    terrain/testviewdata.cpp

    bsa/testbsafile.cpp
    bsa/testcompressedbsafile.cpp

    nif/node.hpp
    nif/testnifstream.cpp
    nif/testphysics.cpp

    sdlutil/gammaramp.cpp
)

source_group(apps\\components-tests FILES ${UNITTEST_SRC_FILES})

openmw_add_executable(components-tests ${UNITTEST_SRC_FILES})

target_link_libraries(components-tests
    GTest::GTest
    GMock::GMock
    components
)

if (USE_QT)
    target_sources(components-tests PRIVATE config/testlaunchersettings.cpp contentselector/testcontentmodel.cpp)
    target_link_libraries(components-tests components_qt)
endif()

if (OPENMW_USE_VULKAN)
    target_sources(components-tests PRIVATE shader/spirvcache.cpp shader/spirvcompiler.cpp shader/spirvpermutations.cpp shader/spirvprogram.cpp
        vulkan/addresstable.cpp vulkan/bindings.cpp vulkan/breadcrumbs.cpp vulkan/commands.cpp vulkan/device.cpp vulkan/deviceprofile.cpp vulkan/frame.cpp
        vulkan/images.cpp vulkan/layers.cpp vulkan/renderpasses.cpp
        vulkan/swapchain.cpp)
endif()

if (WIN32)
    target_sources(components-tests PRIVATE ${CMAKE_SOURCE_DIR}/files/windows/other-apps.manifest)
endif()

# Fix for not visible pthreads functions for linker with glibc 2.15
if (UNIX AND NOT APPLE)
    target_link_libraries(components-tests ${CMAKE_THREAD_LIBS_INIT})
endif()

if (BUILD_WITH_CODE_COVERAGE)
    target_compile_options(components-tests PRIVATE --coverage)
    target_link_libraries(components-tests gcov)
endif()

file(DOWNLOAD
    https://gitlab.com/OpenMW/example-suite/-/raw/8966dab24692555eec720c854fb0f73d108070cd/data/template.omwgame
    ${CMAKE_CURRENT_BINARY_DIR}/data/template.omwgame
    EXPECTED_HASH SHA512=6e38642bcf013c5f496a9cb0bf3ec7c9553b6e86b836e7844824c5a05f556c9391167214469b6318401684b702d7569896bf743c85aee4198612b3315ba778d6
)

target_compile_definitions(components-tests
    PRIVATE OPENMW_DATA_DIR=u8"${CMAKE_CURRENT_BINARY_DIR}/data"
            OPENMW_PROJECT_SOURCE_DIR=u8"${PROJECT_SOURCE_DIR}")

if (MSVC AND PRECOMPILE_HEADERS_WITH_MSVC)
    target_precompile_headers(components-tests PRIVATE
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
