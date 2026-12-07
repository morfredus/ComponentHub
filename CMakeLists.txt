cmake_minimum_required(VERSION 3.21)

# Version read from the VERSION file at the repository root.
set(CH_VERSION_FILE "${CMAKE_SOURCE_DIR}/VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CH_VERSION_FILE}")
file(STRINGS "${CH_VERSION_FILE}" CH_VERSION LIMIT_COUNT 1)
string(STRIP "${CH_VERSION}" CH_VERSION)

project(ComponentHub VERSION "${CH_VERSION}" LANGUAGES CXX)

# Windows : executable, DLL et tests regroupes dans <build>/app (meme disposition pour tout le parc).
if(WIN32)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/app")
endif()


# --- Build recording (best-effort) ------------------------
# Times the real work of the compilers and reports the duration to
# morfAnalytics (POST /api/monitor/activity), WHATEVER the trigger:
# a direct `cmake --build`, `morf upgrade` or a morfDeploy deployment (a
# marker avoids double counting on the morfDeploy side). Without a configured URL
# (machine outside the fleet), it is a silent no-op. Call it BEFORE the targets.
include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/morf/morfdeploy/record_compile.cmake")
morf_enable_compile_recording()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CH_DOMAIN "${CMAKE_SOURCE_DIR}/src/domain")

# --- Dependencies ----------------------------------------------------------
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Widgets PrintSupport)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# --- Shared "morf" modules (vendored copies in third_party/) ---------
# Standalone: no dependency on an external repository, compiled into the executable.
# See third_party/morf/README.md. To resync: scripts/sync-morf.(ps1|sh).
add_subdirectory(third_party/morf/beacon)
add_subdirectory(third_party/morf/update)

# =====================================================================
# Portable core: the domain (src/domain/) + the desktop SQLite storage.
# Depends on NEITHER Qt NOR Arduino.
# =====================================================================
add_library(componenthub_core STATIC
    ${CH_DOMAIN}/csv.cpp
    ${CH_DOMAIN}/inventory_service.cpp
    ${CH_DOMAIN}/project_service.cpp
    ${CH_DOMAIN}/import_export_service.cpp
    src/storage/SQLiteRepositories.cpp
    src/platform/Tar.cpp
    src/platform/Backup.cpp       # consistent backup (VACUUM INTO) + two-step restore
    src/net/HttpClient.cpp        # client HTTP minimal (synchro HomeServerHub)
    src/sync/SyncService.cpp      # PUSH/PULL orchestration towards the hub
)
target_include_directories(componenthub_core PUBLIC ${CH_DOMAIN} ${CMAKE_SOURCE_DIR}/src)
find_package(SQLite3 REQUIRED)
# Name of the SQLite target: recent CMake (4.x) provides SQLite3::SQLite3 and declares the old
# SQLite::SQLite3 obsolete (a warning at every configure); an older CMake (Debian
# on Raspberry Pi) only knows the old name. We therefore take whichever exists.
if(TARGET SQLite3::SQLite3)
    set(CH_SQLITE_TARGET SQLite3::SQLite3)
else()
    set(CH_SQLITE_TARGET SQLite::SQLite3)
endif()
target_link_libraries(componenthub_core PUBLIC nlohmann_json::nlohmann_json ${CH_SQLITE_TARGET})

if(WIN32)
    target_link_libraries(componenthub_core PUBLIC ws2_32)   # winsock2 (HttpClient)
endif()
if(MSVC)
    target_compile_options(componenthub_core PRIVATE /utf-8)
endif()

# =====================================================================
# Qt graphical application (the ONLY place that depends on Qt).
# =====================================================================
set(CH_APP_RESOURCES resources/app.qrc)
if(WIN32)
    list(APPEND CH_APP_RESOURCES resources/app.rc)   # icon of the Windows executable
endif()

add_executable(ComponentHub WIN32
    src/main.cpp
    src/ui/Theme.cpp
    src/ui/Language.cpp
    src/ui/Icons.cpp
    src/ui/MainWindow.cpp
    src/ui/InventoryPage.cpp
    src/ui/ComponentDialog.cpp
    src/ui/LabelDialog.cpp
    src/ui/CategoriesPage.cpp
    src/ui/LocationsPage.cpp
    src/ui/ProjectsPage.cpp
    src/ui/ReferentialsPage.cpp
    src/ui/ImportExportPage.cpp
    src/ui/SettingsPage.cpp
    src/sync/SyncRunner.cpp       # synchronization in a dedicated worker thread (Qt)
    ${CH_APP_RESOURCES}
)
target_link_libraries(ComponentHub PRIVATE componenthub_core Qt6::Widgets Qt6::PrintSupport morfBeacon::morfBeacon morfUpdate::morfUpdate morfUpdate::Widgets)
target_compile_definitions(ComponentHub PRIVATE CH_APP_VERSION="${CH_VERSION}")
find_program(CH_LRELEASE_EXECUTABLE NAMES lrelease lrelease-qt6
    HINTS "${Qt6_DIR}/../../../bin" "$ENV{QT_ROOT}/bin" "/usr/lib/qt6/bin")
if(NOT CH_LRELEASE_EXECUTABLE)
    message(FATAL_ERROR "Qt lrelease not found. Install Qt Linguist tools (qt6-l10n-tools on Debian/Ubuntu, qt6-tools on Arch, or mingw-w64-x86_64-qt6-tools on MSYS2).")
endif()
set(CH_TRANSLATION_QM_FILES)
# Every translations/componenthub_<code>.ts is compiled and embedded; the empty template is
# only a starting point for new languages. A new language needs no change to this file.
file(GLOB CH_TS_PATHS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/translations/componenthub_*.ts")
list(FILTER CH_TS_PATHS EXCLUDE REGEX "componenthub_template\.ts$")
set(CH_TS_NAMES)
foreach(CH_TS_PATH IN LISTS CH_TS_PATHS)
    get_filename_component(CH_TS_NAME "${CH_TS_PATH}" NAME_WE)
    list(APPEND CH_TS_NAMES "${CH_TS_NAME}")
endforeach()
foreach(CH_TS_FILE IN LISTS CH_TS_NAMES)
    set(CH_TS_PATH "${CMAKE_SOURCE_DIR}/translations/${CH_TS_FILE}.ts")
    set(CH_QM_PATH "${CMAKE_CURRENT_BINARY_DIR}/${CH_TS_FILE}.qm")
    add_custom_command(
        OUTPUT "${CH_QM_PATH}"
        COMMAND "${CH_LRELEASE_EXECUTABLE}" "${CH_TS_PATH}" -qm "${CH_QM_PATH}"
        DEPENDS "${CH_TS_PATH}"
        COMMENT "Compiling translation ${CH_TS_FILE}"
        VERBATIM)
    set_source_files_properties("${CH_QM_PATH}"
        PROPERTIES QT_RESOURCE_ALIAS "${CH_TS_FILE}.qm")
    list(APPEND CH_TRANSLATION_QM_FILES "${CH_QM_PATH}")
endforeach()
qt_add_resources(ComponentHub CH_TRANSLATIONS_RESOURCES
    PREFIX "/i18n"
    FILES ${CH_TRANSLATION_QM_FILES})
target_sources(ComponentHub PRIVATE ${CH_TRANSLATION_QM_FILES})
if(MSVC)
    target_compile_options(ComponentHub PRIVATE /utf-8)
endif()

# --- Windows deployment: Qt DLLs (windeployqt) + MinGW DLLs (script) -------
if(WIN32)
    find_program(WINDEPLOYQT_EXE windeployqt
        HINTS "${Qt6_DIR}/../../../bin" "$ENV{QT_ROOT}/bin")
    if(WINDEPLOYQT_EXE)
        add_custom_command(TARGET ComponentHub POST_BUILD
            # --force : sans lui, windeployqt garde une DLL deja presente dont la date est plus recente,
            # meme si elle vient d'un autre environnement MSYS2 (mingw64 / ucrt64) que le compilateur.
            COMMAND "${WINDEPLOYQT_EXE}" --no-translations --compiler-runtime --force "$<TARGET_FILE:ComponentHub>"
            COMMENT "Deploiement des DLL Qt a cote de l'executable")
    endif()
    if(NOT MSVC)
        function(componenthub_msys_path windows_path output)
            string(REGEX REPLACE "^([A-Za-z]):/" "/\\1/" converted "${windows_path}")
            string(SUBSTRING "${converted}" 1 1 drive)
            string(TOLOWER "${drive}" drive)
            string(SUBSTRING "${converted}" 2 -1 tail)
            set(${output} "/${drive}${tail}" PARENT_SCOPE)
        endfunction()
        componenthub_msys_path("${CMAKE_SOURCE_DIR}/scripts/windows/deploy-mingw.sh"
                               COMPONENTHUB_DEPLOY_SCRIPT)
        componenthub_msys_path("${CMAKE_BINARY_DIR}/app" COMPONENTHUB_TARGET_DIR)
        set(_componenthub_cxx "${CMAKE_CXX_COMPILER}")
        if(NOT EXISTS "${_componenthub_cxx}")
            find_program(_componenthub_cxx NAMES "${CMAKE_CXX_COMPILER}" g++.exe)
        endif()
        get_filename_component(COMPONENTHUB_COMPILER_BIN "${_componenthub_cxx}" DIRECTORY)
        componenthub_msys_path("${COMPONENTHUB_COMPILER_BIN}" COMPONENTHUB_TOOLCHAIN_BIN)
        get_filename_component(COMPONENTHUB_MINGW_ROOT "${COMPONENTHUB_COMPILER_BIN}" DIRECTORY)
        get_filename_component(COMPONENTHUB_MSYS_ROOT "${COMPONENTHUB_MINGW_ROOT}" DIRECTORY)
        find_program(COMPONENTHUB_MSYS_BASH bash.exe
            HINTS "${COMPONENTHUB_MSYS_ROOT}/usr/bin"
            NO_DEFAULT_PATH)
        if(COMPONENTHUB_MSYS_BASH)
            add_custom_command(TARGET ComponentHub POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E env
                    "PATH=${COMPONENTHUB_MSYS_ROOT}/usr/bin;${COMPONENTHUB_COMPILER_BIN}"
                    --
                    "${COMPONENTHUB_MSYS_BASH}" "${COMPONENTHUB_DEPLOY_SCRIPT}" "${COMPONENTHUB_TARGET_DIR}" "${COMPONENTHUB_TOOLCHAIN_BIN}"
                VERBATIM
                COMMENT "Copie des DLL MinGW a cote de l'executable")
        else()
            message(WARNING "MSYS2 Bash not found; non-Qt MinGW DLL collection is skipped")
        endif()
    endif()
endif()

# --- Headless smoke test (optional) ----------------------------------
option(CH_BUILD_SMOKE "Construire le test de fumée headless" OFF)
if(CH_BUILD_SMOKE)
    add_executable(ch_smoke src/smoke_main.cpp)
    target_link_libraries(ch_smoke PRIVATE componenthub_core)
endif()

# --- ctest tests of the core (no Qt) ----------------------------------------
# chunked, tolerant JSON, Tar (recursive, hostile archives), SQLite NULL, remote
# badly typed record, backup/restore with attachments, synchronization (thread, cancellation, concurrency).
# Lancer : ctest --output-on-failure
option(CH_BUILD_TESTS "Construire les tests ctest" ON)
if(CH_BUILD_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)
    add_executable(ch_tests tests/test_core.cpp)
    target_link_libraries(ch_tests PRIVATE componenthub_core)
    add_test(NAME ch_tests COMMAND ch_tests)
    # Synchronization: injected fake hub, two SQLite connections (interface + worker thread),
    # cancellation, poison record.
    add_executable(ch_tests_sync tests/test_sync.cpp)
    target_link_libraries(ch_tests_sync PRIVATE componenthub_core Threads::Threads)
    add_test(NAME ch_tests_sync COMMAND ch_tests_sync)
    # SyncRunner (Qt worker thread): lifecycle, one task at a time, cancellation, bounded shutdown.
    add_executable(ch_tests_runner tests/test_runner.cpp src/sync/SyncRunner.cpp)
    target_link_libraries(ch_tests_runner PRIVATE componenthub_core Qt6::Core)
    add_test(NAME ch_tests_runner COMMAND ch_tests_runner)
    # Label field preferences: legacy settings, empty captions, per-paper isolation and i18n.
    add_executable(ch_tests_labels tests/test_labels.cpp src/ui/LabelDialog.cpp src/ui/Language.cpp)
    target_link_libraries(ch_tests_labels PRIVATE componenthub_core Qt6::Widgets Qt6::PrintSupport)
    add_test(NAME ch_tests_labels COMMAND ch_tests_labels)
    set_tests_properties(ch_tests_labels PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Reports the compile duration to morfAnalytics after the executable is linked.
morf_record_target_build(ComponentHub "ComponentHub")

# Windows : les tests (QT_QPA_PLATFORM=offscreen) exigent le plugin qoffscreen a cote des DLL ;
# windeployqt ne deploie que qwindows. Sans lui Qt ouvre une boite d'erreur modale.
if(WIN32)
    find_file(CH_QOFFSCREEN qoffscreen.dll
        HINTS "${Qt6_DIR}/../../../share/qt6/plugins/platforms"
              "${Qt6_DIR}/../../../plugins/platforms"
              "$ENV{QT_ROOT}/share/qt6/plugins/platforms"
        NO_DEFAULT_PATH)
    if(CH_QOFFSCREEN)
        add_custom_target(componenthub_offscreen ALL
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CH_QOFFSCREEN}"
                "${CMAKE_BINARY_DIR}/app/platforms/qoffscreen.dll")
    endif()
endif()
