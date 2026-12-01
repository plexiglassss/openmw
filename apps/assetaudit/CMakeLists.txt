openmw_add_executable(openmw-asset-audit main.cpp)
target_link_libraries(openmw-asset-audit components)
if (WIN32)
    # CompareStringOrdinal requires Vista declarations before the inherited OSG
    # precompiled headers can default the Windows API level to Windows 2000.
    target_compile_definitions(openmw-asset-audit PRIVATE WINVER=0x0600 _WIN32_WINNT=0x0600)
    target_sources(openmw-asset-audit PRIVATE ${CMAKE_SOURCE_DIR}/files/windows/other-apps.manifest)
endif()
if (NOT APPLE)
    install(TARGETS openmw-asset-audit ${runtime_dependency_arguments})
    install(FILES Run-Asset-Audit.cmd ASSET-AUDIT.txt Run-Asset-Usage-Review.cmd Trace-Asset-Failures.cmd
        asset_usage.py asset_trace.py asset_usage_wizard.py engine-resource-rules.json ASSET-USAGE.txt DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

if (MINGW)
    target_link_options(openmw-asset-audit PRIVATE -municode)
endif()
