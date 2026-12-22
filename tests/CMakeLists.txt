project(tests)
include(ECMMarkAsTest)
include(ECMMarkNonGuiExecutable)

set(TEST_SOURCES
    FileSystem_test.cpp
    GZip_test.cpp
    GradleSpecifier_test.cpp
    MojangVersionFormat_test.cpp
    Library_test.cpp
    ResourceFolderModel_test.cpp
    ResourcePackParse_test.cpp
    TexturePackParse_test.cpp
    DataPackParse_test.cpp
    ShaderPackParse_test.cpp
    WorldSaveParse_test.cpp
    ParseUtils_test.cpp
    Task_test.cpp
    INIFile_test.cpp
    JavaVersion_test.cpp
    Packwiz_test.cpp
    Index_test.cpp
    Version_test.cpp
    OfflineCacheUtils_test.cpp
    OfflineVerify_test.cpp
    ModrinthUrl_test.cpp
    MetaComponentParse_test.cpp
    XmlLogs_test.cpp
    Commandline_test.cpp
)

# NOTE(@getchoo): Very funny way of aliasing the Qt generated `main` test functions to respective filenames
# This is required for any test file passed to `create_test_sourcelist()`
foreach(src ${TEST_SOURCES})
    cmake_path(GET src STEM funcName)
    set_source_files_properties(${src} PROPERTIES COMPILE_DEFINITIONS main=${funcName})
    list(APPEND TEST_NAMES ${funcName})
endforeach()

create_test_sourcelist(DRIVER_SOURCES LauncherTests.cpp ${TEST_SOURCES})
add_executable(LauncherTests ${DRIVER_SOURCES})
target_link_libraries(LauncherTests PRIVATE Launcher_logic Qt${QT_VERSION_MAJOR}::Test)

# Add back some stuff ECMAddTests would (https://api.kde.org/ecm/module/ECMAddTests.html)
ecm_mark_as_test(LauncherTests)
# NOTE(@getchoo): This is only for parity with our previous configurations, which all had no GUI
# In the future this might change....and I don't know how to handle it right now. Have fun!
ecm_mark_nongui_executable(LauncherTests)
# "The tests will be build with -DQT_FORCE_ASSERTS to enable assertions in the test executable even for release builds"
target_compile_definitions(LauncherTests PRIVATE QT_FORCE_ASSERTS)

if(WIN32)
    set(TEST_TEMP_DIR "${CMAKE_CURRENT_BINARY_DIR}/tmp")
    file(MAKE_DIRECTORY "${TEST_TEMP_DIR}")
endif()

foreach(test ${TEST_NAMES})
    string(REPLACE "_test" "" display_name ${test})
    add_test(NAME ${display_name} COMMAND LauncherTests ${test})
    if(WIN32)
        set_tests_properties(${display_name} PROPERTIES
            ENVIRONMENT "TEMP=${TEST_TEMP_DIR};TMP=${TEST_TEMP_DIR}"
        )
    endif()
endforeach()

# Tests that need a fully initialized Application. They run in their own process, offscreen, with a temporary data directory.
add_executable(LauncherIntegrationTests integration/OfflineIntegration_test.cpp integration/TestServer.h)
target_link_libraries(LauncherIntegrationTests PRIVATE Launcher_logic Qt${QT_VERSION_MAJOR}::Test)
add_dependencies(LauncherIntegrationTests JavaCheck ForgeProcessors NewLaunch)
ecm_mark_as_test(LauncherIntegrationTests)
# a small runtime is created with jlink to test the installation of Java, these tests are skipped without it
get_filename_component(JAVA_BIN_DIR "${Java_JAVAC_EXECUTABLE}" DIRECTORY)
find_program(JLINK_EXECUTABLE jlink HINTS "${JAVA_BIN_DIR}")
if(NOT JLINK_EXECUTABLE)
    set(JLINK_EXECUTABLE "")
endif()
target_compile_definitions(LauncherIntegrationTests PRIVATE QT_FORCE_ASSERTS JLINK_EXECUTABLE="${JLINK_EXECUTABLE}")
add_test(NAME OfflineIntegration COMMAND LauncherIntegrationTests)
set(OFFLINE_INTEGRATION_ENV "QT_QPA_PLATFORM=offscreen")
set_tests_properties(OfflineIntegration PROPERTIES ENVIRONMENT "${OFFLINE_INTEGRATION_ENV}" TIMEOUT 300)
if(TARGET Qt${QT_VERSION_MAJOR}::QOffscreenIntegrationPlugin)
    set_tests_properties(OfflineIntegration PROPERTIES
        ENVIRONMENT_MODIFICATION "QT_PLUGIN_PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt${QT_VERSION_MAJOR}::QOffscreenIntegrationPlugin>/.."
    )
endif()

#[[
# TODO(@getchoo): Use this when we can use CMake 4.4 as our minimum version....one day
discover_tests(
    COMMAND LauncherTests
    DISCOVERY_ARGS -N
    DISCOVERY_MATCH "^(.+)$"
    TEST_NAME "\\1"
    TEST_ARGS "\\1"
)
]]#
