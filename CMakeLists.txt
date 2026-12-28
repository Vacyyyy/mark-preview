cmake_minimum_required(VERSION 3.16)
project(mark-preview LANGUAGES C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
pkg_check_modules(WEBKIT REQUIRED IMPORTED_TARGET webkit2gtk-4.1)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0 gio-2.0)
find_library(CMARK cmark-gfm REQUIRED)
find_library(EXTENSIONS cmark-gfm-extensions REQUIRED)

add_library(renderer STATIC src/renderer.cpp)
target_include_directories(renderer PRIVATE ${CMAKE_CURRENT_BINARY_DIR} src)
target_link_libraries(renderer PUBLIC ${CMARK} ${EXTENSIONS} PkgConfig::GLIB)

add_executable(mp-render src/render_tool.cpp)
target_link_libraries(mp-render PRIVATE renderer)

# Plasma caches task icons by name even when the system profile changes.
file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/packaging/mark-preview.png" iconHash)
string(SUBSTRING "${iconHash}" 0 12 iconId)
set(MARK_PREVIEW_ICON "mark-preview-${iconId}")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/packaging/mark-preview.desktop" desktopContent)
string(REGEX REPLACE "(^|\n)Icon=mark-preview(\r?\n|$)" "\\1Icon=${MARK_PREVIEW_ICON}\\2" desktopContent "${desktopContent}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/mark-preview.desktop" "${desktopContent}")

add_executable(mark-preview-viewer src/viewer.cpp)
target_include_directories(mark-preview-viewer PRIVATE src)
target_link_libraries(mark-preview-viewer PRIVATE renderer PkgConfig::GTK3 PkgConfig::WEBKIT PkgConfig::GLIB)
target_compile_definitions(mark-preview-viewer PRIVATE
    MARK_PREVIEW_ICON="${MARK_PREVIEW_ICON}"
    RESOURCE_PATH="${CMAKE_INSTALL_PREFIX}/share/mark-preview/viewer.gresource")

add_executable(mark-preview src/launcher.c)
target_include_directories(mark-preview PRIVATE src)
target_compile_definitions(mark-preview PRIVATE
    VIEWER_PATH="${CMAKE_INSTALL_PREFIX}/libexec/mark-preview/mark-preview-viewer")

install(TARGETS mark-preview DESTINATION bin)
install(TARGETS mark-preview-viewer DESTINATION libexec/mark-preview)
install(FILES viewer.gresource DESTINATION share/mark-preview)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mark-preview.desktop DESTINATION share/applications)
install(FILES packaging/mark-preview.png DESTINATION share/icons/hicolor/256x256/apps
        RENAME "${MARK_PREVIEW_ICON}.png")
install(FILES LICENSE DESTINATION share/licenses/mark-preview)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/licenses")
    install(DIRECTORY licenses/ DESTINATION share/licenses/mark-preview)
endif()
