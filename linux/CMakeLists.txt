# Linux desktop host `sumeru-gui`: the Svelte UI (dist/) in WebKitGTK, a tray, and
# `window.__sumeru.api` bridged to `sumeru engine`. scripts/build-linux.sh builds the packages.
find_package(PkgConfig REQUIRED)
pkg_check_modules(SUMERU_GTK REQUIRED IMPORTED_TARGET
  webkit2gtk-4.1 libsoup-3.0 ayatana-appindicator3-0.1 gio-unix-2.0)
set(SUMERU_GUI_DIST "${CMAKE_SOURCE_DIR}/dist" CACHE PATH "Built Svelte UI (npm run build)")
set(SUMERU_GUI_DOCS "${CMAKE_SOURCE_DIR}/docs/.vitepress/dist" CACHE PATH
  "Built VitePress docs (npm run docs:build)")

add_library(sumeru_gui_core STATIC src/files.cpp src/engine_link.cpp)
target_include_directories(sumeru_gui_core PUBLIC src)
target_link_libraries(sumeru_gui_core PUBLIC sumeru_engine PkgConfig::SUMERU_GTK)
sumeru_strict(sumeru_gui_core)

# Built next to `sumeru`, with dist/, docs/ and the icon linked beside it, so the build tree runs
# like an install: `sumeru` with no command execs its sibling `sumeru-gui`.
add_executable(sumeru-gui src/main.cpp src/host.cpp src/docs_server.cpp)
target_link_libraries(sumeru-gui PRIVATE sumeru_gui_core)
set_target_properties(sumeru-gui PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/engine")
sumeru_strict(sumeru-gui)
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/engine")
foreach(pair IN ITEMS "${SUMERU_GUI_DIST}|dist" "${SUMERU_GUI_DOCS}|docs" "${CMAKE_CURRENT_SOURCE_DIR}/icons/256x256.png|sumeru.png")
  string(REPLACE "|" ";" pair "${pair}")
  list(GET pair 0 from)
  list(GET pair 1 to)
  file(CREATE_LINK "${from}" "${CMAKE_BINARY_DIR}/engine/${to}" SYMBOLIC)
endforeach()

add_executable(gui_test tests/gui_test.cpp)
target_link_libraries(gui_test PRIVATE sumeru_gui_core sumeru_test_main)
sumeru_strict(gui_test)
add_test(NAME gui_test COMMAND gui_test)
set_tests_properties(gui_test PROPERTIES
  ENVIRONMENT "SUMERU_FAKE_ENGINE=${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_engine.py")

# Install: /usr/lib/sumeru/{sumeru,sumeru-gui,dist,docs,sumeru.png}, /usr/bin/sumeru -> it, and
# the desktop entry and icons under the same names the Tauri bundles used (app id com.sumeru.app).
# Component `app` only: dependencies' own install rules stay out of the packages.
set(SUMERU_APP_DIR lib/sumeru)
install(TARGETS sumeru sumeru-gui RUNTIME DESTINATION ${SUMERU_APP_DIR} COMPONENT app)
install(DIRECTORY "${SUMERU_GUI_DIST}/" DESTINATION ${SUMERU_APP_DIR}/dist COMPONENT app)
install(DIRECTORY "${SUMERU_GUI_DOCS}/" DESTINATION ${SUMERU_APP_DIR}/docs COMPONENT app OPTIONAL)
install(FILES icons/256x256.png DESTINATION ${SUMERU_APP_DIR} RENAME sumeru.png COMPONENT app)
file(CREATE_LINK ../${SUMERU_APP_DIR}/sumeru "${CMAKE_CURRENT_BINARY_DIR}/sumeru" SYMBOLIC)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/sumeru" DESTINATION bin COMPONENT app)
install(FILES sumeru.desktop DESTINATION share/applications COMPONENT app)
foreach(size 32x32 128x128 256x256 512x512)
  install(FILES icons/${size}.png DESTINATION share/icons/hicolor/${size}/apps RENAME sumeru.png COMPONENT app)
endforeach()

set(CPACK_PACKAGE_NAME sumeru)
set(CPACK_PACKAGE_VENDOR "Pratyush Chauhan")
set(CPACK_PACKAGE_CONTACT "Pratyush Chauhan")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Local MCP funnel desktop app")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/PratyushChauhan/sumeru")
set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
set(CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};sumeru;app;/")
set(CPACK_GENERATOR DEB RPM)
set(CPACK_STRIP_FILES ON)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION utils)
set(CPACK_DEBIAN_PACKAGE_DEPENDS ca-certificates)  # HTTPS trust store; libraries are added below
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
set(CPACK_RPM_PACKAGE_LICENSE MIT)
set(CPACK_RPM_PACKAGE_REQUIRES ca-certificates)
set(CPACK_RPM_PACKAGE_AUTOREQ ON)
set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION /usr/lib /usr/share/applications /usr/share/icons
  /usr/share/icons/hicolor /usr/share/icons/hicolor/32x32 /usr/share/icons/hicolor/32x32/apps
  /usr/share/icons/hicolor/128x128 /usr/share/icons/hicolor/128x128/apps
  /usr/share/icons/hicolor/256x256 /usr/share/icons/hicolor/256x256/apps
  /usr/share/icons/hicolor/512x512 /usr/share/icons/hicolor/512x512/apps)
include(CPack)
