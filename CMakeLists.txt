cmake_minimum_required(VERSION 3.22)

project(QueMusic VERSION 0.9.2 LANGUAGES CXX)

if(APPLE)
    enable_language(OBJCXX)
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOMOC_PATH_PREFIX ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 构建开关（LTO / QML 静态检查 / qmltc；qmltc 为实验性，默认关闭，见 cmake/qmltc.cmake）
option(QUEMUSIC_ENABLE_LTO "Release 构建启用 LTO/IPO" ON)
option(QUEMUSIC_QML_LINT "构建时对 QML 执行 qmllint" ON)
option(QUEMUSIC_ENABLE_QMLTC "启用 qmltc 类型编译（实验性）" OFF)
option(QUEMUSIC_STRIP_SYMBOLS "Release 剥离可执行文件符号表" ON)
option(QUEMUSIC_SLIM_RUNTIME "部署时精简 Qt 运行时" ON)

# 统一输出目录：可执行文件与动态库放 bin/，静态库放 lib/
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# 最低 Qt 6.11（音频输出使用 QAudioSink::start(Callback) 实时回调，6.11+ 公开 API）；
# 正式发布基线为 Qt 6.12.1（支持 setNativePeriodFrameCount，随包 FFmpeg 9.0.2 / libavcodec 63）
find_package(Qt6 6.11 REQUIRED COMPONENTS Core Gui Qml Quick Network Multimedia Concurrent Sql ShaderTools Widgets)

if(COMMAND qt_policy)
    qt_policy(SET QTP0001 OLD)
endif()

# 第三方依赖（QWindowKit、TagLib、zlib）与部署辅助函数
add_subdirectory(cmake)

# 歌词 PV 的 C++ 计算内核（独立 QML 模块 LyricPvCore，可被其它 PV 效果复用）
add_subdirectory(cpp/lyricpvcore)

set(CMAKE_BUILD_RPATH_USE_ORIGIN TRUE)

# Windows 资源文件由模板生成，版本号单一来源是 project(VERSION)；
# 无条件生成（macOS/Linux 也产出，便于本地核对），仅 Windows 把它编进目标
configure_file(icon.rc.in "${CMAKE_CURRENT_BINARY_DIR}/icon.rc" @ONLY)

qt_add_executable(${PROJECT_NAME}
    main.cpp
    $<$<PLATFORM_ID:Windows>:${CMAKE_CURRENT_BINARY_DIR}/icon.rc>
)

# 应用内关于页版本号单一来源：由 CMake 注入，避免手写版本号漂移
target_compile_definitions(${PROJECT_NAME} PRIVATE QUEMUSIC_VERSION="${PROJECT_VERSION}")

target_include_directories(${PROJECT_NAME} PRIVATE
    # 生成的 icon.rc 在二进制目录，其 ICON 行仍按相对路径引用源目录的 resources/icon.ico，
    # 把源目录加进搜索路径让 RC 编译器（rc.exe / windres）能找到
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/platform
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/desktopwidgets
    ${CMAKE_CURRENT_SOURCE_DIR}/widgets
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/playback
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/webdav
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/plugins
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/module
    ${CMAKE_CURRENT_SOURCE_DIR}/api
    ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/taglib/taglib
    ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/taglib/taglib/toolkit
    ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/taglib/taglib/mpeg
    ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/taglib/taglib/mpeg/id3v2
    ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/taglib/taglib/mpeg/id3v2/frames
)

# 预编译 Qt 主头文件，降低全量编译时间
target_precompile_headers(${PROJECT_NAME} PRIVATE
    <QtCore/QtCore>
    <QtGui/QtGui>
    <QtQml/QtQml>
    <QtQuick/QtQuick>
    <QtNetwork/QtNetwork>
    <QtMultimedia/QtMultimedia>
)

# 函数/数据分节 + 链接期垃圾回收（剥离未引用代码）
if(NOT MSVC AND NOT APPLE AND NOT CMAKE_BUILD_TYPE MATCHES "^[Dd]ebug$")
    target_compile_options(${PROJECT_NAME} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${PROJECT_NAME} PRIVATE -Wl,--gc-sections)
endif()

# 剥离符号表（MinGW Release 默认带完整 COFF 符号表，约占 exe 37%）
if(QUEMUSIC_STRIP_SYMBOLS AND NOT MSVC AND NOT APPLE)
    target_link_options(${PROJECT_NAME} PRIVATE
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Wl,-s>")
endif()

# LTO：合并本工程各翻译单元（Qt 动态库不参与）
if(QUEMUSIC_ENABLE_LTO AND NOT CMAKE_BUILD_TYPE MATCHES "^[Dd]ebug$")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT QUEMUSIC_IPO_SUPPORTED OUTPUT QUEMUSIC_IPO_ERROR LANGUAGES CXX)
    if(QUEMUSIC_IPO_SUPPORTED)
        set_property(TARGET ${PROJECT_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        set_property(TARGET ${PROJECT_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)
        message(STATUS "QueMusic: LTO 已启用")
    else()
        message(WARNING "QueMusic: 当前工具链不支持 LTO，已跳过（${QUEMUSIC_IPO_ERROR}）")
    endif()
endif()

# 按平台设置应用类型：Windows 用 GUI 子系统，macOS 生成 .app bundle
if(WIN32)
    set_target_properties(${PROJECT_NAME} PROPERTIES
        WIN32_EXECUTABLE TRUE
    )
elseif(APPLE)
    set_target_properties(${PROJECT_NAME} PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_BUNDLE_NAME "QueMusic"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.bronekox.quemusic"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/packaging/Info.plist.in"
    )
    # icon.icns 已入库（modern 全出血样式，macOS 26+ 系统自动裁 squircle；
    # 生成方式见 packaging/make-icons.py）。注意：CMake 的 Ninja/Makefile
    # 生成器不拷贝 RESOURCE 目标属性，要用源文件级 MACOSX_PACKAGE_LOCATION。
    set(QUEMUSIC_BUNDLE_ICNS "${CMAKE_CURRENT_SOURCE_DIR}/resources/app/icon.icns")
    if(EXISTS "${QUEMUSIC_BUNDLE_ICNS}")
        set_target_properties(${PROJECT_NAME} PROPERTIES
            MACOSX_BUNDLE_ICON_FILE "icon.icns"
        )
        set_source_files_properties("${QUEMUSIC_BUNDLE_ICNS}" PROPERTIES
            MACOSX_PACKAGE_LOCATION Resources
        )
        target_sources(${PROJECT_NAME} PRIVATE "${QUEMUSIC_BUNDLE_ICNS}")
    else()
        message(WARNING "QueMusic: 缺少 resources/app/icon.icns，bundle 将没有图标；"
            "在 macOS 上运行 python3 packaging/make-icons.py icns 生成")
    endif()
endif()

set_source_files_properties(
    components/Theme.qml
    components/ShortCut.qml
    components/Options.qml
    components/Desktop.qml
    components/Fonts.qml
    lyricsui/LyricsFreeConfig.qml
    lyricsui/Lyrics3DConfig.qml
    PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

# QML 按目录递归收集：新增文件不必再改本文件
file(GLOB_RECURSE QML_COMPONENTS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} CONFIGURE_DEPENDS "components/*.qml")
file(GLOB_RECURSE LAYOUT_QML RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} CONFIGURE_DEPENDS "layout/*.qml")
file(GLOB_RECURSE PAGE_QML RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} CONFIGURE_DEPENDS "pages/*.qml")
#file(GLOB_RECURSE PAGE_SET_QML RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} CONFIGURE_DEPENDS "pages/settings/*.qml")
file(GLOB_RECURSE LYRICS_UI_QML RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} CONFIGURE_DEPENDS "lyricsui/*.qml")


# 系统媒体集成（SMTC / MPRIS2 / Now Playing）：一个模块，按平台选后端
set(QUE_MUSIC_MEDIA_SOURCES
    cpp/platform/media/MediaSession.h
    cpp/platform/media/MediaSession.cpp
    cpp/platform/media/MediaSessionBackend.h
)
if(WIN32)
    list(APPEND QUE_MUSIC_MEDIA_SOURCES
        cpp/platform/media/WindowsSmtcManager.h
        cpp/platform/media/WindowsSmtcManager.cpp
        cpp/platform/media/SmtcMediaSessionBackend.h
        cpp/platform/media/SmtcMediaSessionBackend.cpp)
elseif(UNIX AND NOT APPLE)
    # MPRIS2 依赖 QtDBus；没有该模块时退化为“无系统媒体控制”
    find_package(Qt6 QUIET COMPONENTS DBus)
    if(TARGET Qt6::DBus)
        list(APPEND QUE_MUSIC_MEDIA_SOURCES
            cpp/platform/media/MprisMediaSessionBackend.h
            cpp/platform/media/MprisMediaSessionBackend.cpp)
    endif()
endif()

# 系统全局快捷键（RegisterHotKey / Carbon / X11 GrabKey）：一个模块，按平台选后端
set(QUE_MUSIC_HOTKEY_SOURCES
    cpp/platform/hotkeys/GlobalShortcutManager.h
    cpp/platform/hotkeys/GlobalShortcutManager.cpp
    cpp/platform/hotkeys/GlobalShortcutBackend.h
    cpp/platform/hotkeys/NullHotkeyBackend.h
)
if(WIN32)
    list(APPEND QUE_MUSIC_HOTKEY_SOURCES
        cpp/platform/hotkeys/WindowsHotkeyBackend.h
        cpp/platform/hotkeys/WindowsHotkeyBackend.cpp)
elseif(APPLE)
    # Carbon 后端是 Objective-C++，只把头文件列进主目标（供 IDE），实现随 quemusic_hotkey_mac 库编译
    list(APPEND QUE_MUSIC_HOTKEY_SOURCES
        cpp/platform/hotkeys/MacHotkeyBackend.h)
elseif(UNIX AND NOT APPLE)
    # X11 GrabKey 需要 X11 开发头文件；Wayland / 无 X11 时退化为不支持（媒体键仍走 MPRIS）
    find_package(X11 QUIET)
    if(X11_FOUND)
        list(APPEND QUE_MUSIC_HOTKEY_SOURCES
            cpp/platform/hotkeys/X11HotkeyBackend.h
            cpp/platform/hotkeys/X11HotkeyBackend.cpp)
    endif()
endif()

# qmltc 白名单 / 跳过清单（QUEMUSIC_ENABLE_QMLTC=ON 且布局满足条件时才真正启用）
set(QUE_MUSIC_QMLTC_ACTIVE FALSE)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/qmltc.cmake)

set(QUE_MUSIC_QML_MODULE_OPTIONS)
if(NOT QUEMUSIC_QML_LINT)
    list(APPEND QUE_MUSIC_QML_MODULE_OPTIONS NO_LINT)
endif()
if(QUE_MUSIC_QMLTC_ACTIVE)
    list(APPEND QUE_MUSIC_QML_MODULE_OPTIONS ENABLE_TYPE_COMPILER)
endif()

qt6_add_qml_module(${PROJECT_NAME} # 默认导入项目的
    URI QueMusic
    VERSION 1.0
    ${QUE_MUSIC_QML_MODULE_OPTIONS}
    QML_FILES
        main.qml
        api/qrcode.js
        components/playlistqueue.js
        components/accountsource.js
        ${LAYOUT_QML}
        ${LYRICS_UI_QML}
        ${PAGE_QML}
        ${QML_COMPONENTS}

    RESOURCES
        resources/window-bar/close.svg resources/window-bar/closed.svg
        resources/window-bar/airplay.svg resources/window-bar/airplayd.svg
        resources/window-bar/maximize.svg resources/window-bar/maximized.svg
        resources/window-bar/minimize.svg resources/window-bar/minimized.svg
        resources/window-bar/restore.svg resources/window-bar/restored.svg
        resources/window-bar/return.svg resources/window-bar/returnd.svg
        resources/window-bar/setting.svg resources/window-bar/settingd.svg
        resources/icon.ico
        resources/icon.png
        resources/app/icon-macos-canvas-modern.png
        resources/app/icon-macos-canvas-legacy.png
        resources/tray-icon.png
        resources/tray-icon@2x.png
        resources/loader-light.gif
        resources/loader-dark.gif
        resources/pic/back1.jpg
        resources/pic/back2.jpg
        resources/pic/back3.jpg
        resources/pic/cloudRainbow.png
        resources/app/header.png
        resources/app/rainbowMusicIcon.jpg
        resources/fonts/feather.ttf
        resources/fonts/Figtree.otf
        resources/app/cd.png
        resources/app/cdpoint.png
        resources/app/icons/qticon.png
        resources/app/icons/qwk.png
    SOURCES
        shaders/MeshGradientItem.cpp
        shaders/MeshGradientItem.h
        shaders/LyricsStage.cpp
        shaders/LyricsStage.h
        cpp/AppModels.h
        cpp/MediaTypes.h
        cpp/DbService.cpp
        cpp/DbService.h
        cpp/module/CoverHelper.cpp
        cpp/module/CoverHelper.h
        cpp/module/ColorExtractor.cpp
        cpp/module/ColorExtractor.h
        cpp/module/GetWave.cpp
        cpp/module/GetWave.h
        cpp/module/StreamCacheManager.cpp
        cpp/module/StreamCacheManager.h
        cpp/FolderModel.cpp
        cpp/FolderModel.h
        cpp/DownloadManager.cpp
        cpp/DownloadManager.h
        cpp/DownloadedMusicModel.cpp
        cpp/DownloadedMusicModel.h
        cpp/Favorites.cpp
        cpp/Favorites.h
        cpp/AccountManager.cpp
        cpp/AccountManager.h
        widgets/AppSettings.cpp
        widgets/AppSettings.h
        widgets/Config.cpp
        widgets/Config.h
        widgets/AppFont.cpp
        widgets/AppFont.h
        widgets/Style.cpp
        widgets/Style.h
        cpp/LocalLyricsReader.cpp
        cpp/LocalLyricsReader.h
        cpp/module/SpringAnimator.cpp
        cpp/module/SpringAnimator.h
        cpp/module/CustomFlow.cpp
        cpp/module/CustomFlow.h
        cpp/QueueModel.cpp
        cpp/QueueModel.h
        cpp/playback/Playback.cpp
        cpp/playback/Playback.h
        cpp/playback/PlaybackCursor.h
        cpp/playback/PlaybackHistory.cpp
        cpp/playback/PlaybackHistory.h
        cpp/LocalMusicScanner.cpp
        cpp/LocalMusicScanner.h
        cpp/webdav/WebDavCache.cpp
        cpp/webdav/WebDavCache.h
        cpp/webdav/WebDavClient.cpp
        cpp/webdav/WebDavClient.h
        cpp/webdav/WebDavModel.cpp
        cpp/webdav/WebDavModel.h
        cpp/webdav/WebDavStore.cpp
        cpp/webdav/WebDavStore.h
        cpp/plugins/PluginMarket.cpp
        cpp/plugins/PluginMarket.h
        cpp/plugins/PluginStore.cpp
        cpp/plugins/PluginStore.h
        cpp/plugins/ZipReader.cpp
        cpp/plugins/ZipReader.h
        cpp/SearchResultModel.cpp
        cpp/SearchResultModel.h
        cpp/LogManager.cpp
        cpp/LogManager.h
        cpp/MvProxy.cpp
        cpp/MvProxy.h
        cpp/daemon/ProcessMode.h
        cpp/daemon/DaemonHost.cpp
        cpp/daemon/DaemonHost.h
        cpp/daemon/PlaybackRpcHandler.cpp
        cpp/daemon/PlaybackRpcHandler.h
        cpp/daemon/ApiRpcHandler.cpp
        cpp/daemon/ApiRpcHandler.h
        cpp/desktopwidgets/DesktopWidgetTheme.cpp
        cpp/desktopwidgets/DesktopWidgetTheme.h
        cpp/desktopwidgets/DesktopLyricsWindow.cpp
        cpp/desktopwidgets/DesktopLyricsWindow.h
        cpp/desktopwidgets/DesktopMiniPlayerWindow.cpp
        cpp/desktopwidgets/DesktopMiniPlayerWindow.h
        cpp/desktopwidgets/DesktopWidgetsController.cpp
        cpp/desktopwidgets/DesktopWidgetsController.h
        cpp/ipc/IpcProtocol.cpp
        cpp/ipc/IpcProtocol.h
        cpp/ipc/IpcServer.cpp
        cpp/ipc/IpcServer.h
        cpp/ipc/IpcClient.cpp
        cpp/ipc/IpcClient.h
        cpp/ipc/SpectrumShm.cpp
        cpp/ipc/SpectrumShm.h
        cpp/proxy/AudioEngineRemote.cpp
        cpp/proxy/AudioEngineRemote.h
        cpp/proxy/PlaybackRemote.cpp
        cpp/proxy/PlaybackRemote.h
        cpp/proxy/QueueModelRemote.cpp
        cpp/proxy/QueueModelRemote.h
        cpp/proxy/DownloadManagerRemote.cpp
        cpp/proxy/DownloadManagerRemote.h
        widgets/App.cpp
        widgets/App.h
        ${QUE_MUSIC_MEDIA_SOURCES}
        ${QUE_MUSIC_HOTKEY_SOURCES}
        widgets/SystemTrayManager.cpp
        widgets/SystemTrayManager.h
        cpp/platform/WindowsAppIdentity.cpp
        cpp/platform/WindowsAppIdentity.h
        cpp/platform/WindowsForeground.cpp
        cpp/platform/WindowsForeground.h
        cpp/platform/RecordingKeyCapture.cpp
        cpp/platform/RecordingKeyCapture.h
        cpp/audio/AudioEngine.cpp
        cpp/audio/AudioEngine.h
        cpp/audio/AudioDsp.cpp
        cpp/audio/AudioDsp.h
        cpp/audio/AudioRing.h
        cpp/audio/AudioSpectrumSink.h
        cpp/audio/FfmpegDecoder.cpp
        cpp/audio/FfmpegDecoder.h
        cpp/audio/PitchShifter.cpp
        cpp/audio/PitchShifter.h
        cpp/audio/TimeStretch.cpp
        cpp/audio/TimeStretch.h
        api/ApiActions.h
        api/ApiCommon.h
        api/ApiResultRouter.cpp
        api/ApiResultRouter.h
        api/LocalMedia.cpp
        api/LocalMedia.h
        api/LyricTimeline.h
        api/MusicApiService.cpp
        api/MusicApiService.h
        api/MusicSource.cpp
        api/MusicSource.h
        api/OnlineListModel.cpp
        api/OnlineListModel.h
        api/PlaybackCoordinator.cpp
        api/PlaybackCoordinator.h
        api/QualityHashCache.cpp
        api/QualityHashCache.h
        api/SelfCheck.cpp
        api/SelfCheck.h
        api/sources/ScriptSourceHost.cpp
        api/sources/ScriptSourceHost.h
        api/platform/NeteaseCloudApi.cpp
        api/platform/NeteaseCloudApi.h
        api/platform/KugouApi.cpp
        api/platform/KugouApi.h
        api/platform/BilibiliApi.cpp
        api/platform/BilibiliApi.h
        api/platform/QQMusicApi.cpp
        api/platform/QQMusicApi.h
        api/platform/SpotifyApi.cpp
        api/platform/SpotifyApi.h
        api/platform/AppleMusicApi.cpp
        api/platform/AppleMusicApi.h
)

qt6_add_shaders(${PROJECT_NAME} "effectshaders"
    PREFIX
        "/shaders"
    BATCHABLE
    FILES
        shaders/lyricfade.frag
        shaders/cardblur.frag
        shaders/cardblur_hq.frag
        shaders/bg_cubes.frag
        shaders/bg_stars.frag
        shaders/bg_stage.frag
        shaders/bg_void.frag
        shaders/lyricplane.frag
        shaders/lyricFill.frag
)

qt6_add_shaders(${PROJECT_NAME} "bgshaders"
    PREFIX
        "/"
    BATCHABLE
    FILES
        shaders/background.vert
        shaders/fluid.frag
        shaders/classic.frag
        shaders/stage.vert
        shaders/stage.frag
)

# QCloudMusicApi：网易云音乐在线接口（crypto++ 随其源码放在 api/QCloudMusicApi/3rdparty）
add_subdirectory(api/QCloudMusicApi)
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/api/QCloudMusicApi)

target_link_libraries(${PROJECT_NAME}
    PRIVATE
        Qt6::Core
        Qt6::Sql
        Qt6::Gui
        Qt6::Widgets
        Qt6::Qml
        Qt6::Quick
        Qt6::Network
        Qt6::Multimedia
        Qt6::Concurrent
        QCloudMusicApi
        quemusic::taglib
        quemusic::zlib
        quemusic::ffmpeg
        cryptopp::cryptopp
        LyricPvCore
        LyricPvCoreplugin
        QWindowKit::Quick
)

# 系统媒体集成：按平台编译后端
if(WIN32)
    target_compile_definitions(${PROJECT_NAME} PRIVATE QUEMUSIC_HAS_SMTC)
elseif(APPLE)
    # Now Playing 后端是 Objective-C++（OBJCXX 已在文件顶部启用），单独成库，避免影响主目标的 PCH
    add_library(quemusic_media_mac STATIC
        cpp/platform/media/MacMediaSessionBackend.h
        cpp/platform/media/MacMediaSessionBackend.mm
        cpp/platform/mac/MacPlaybackActivity.h
        cpp/platform/mac/MacPlaybackActivity.mm)
    target_include_directories(quemusic_media_mac PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp/platform/media)
    target_compile_options(quemusic_media_mac PRIVATE "-fobjc-arc")
    target_link_libraries(quemusic_media_mac PUBLIC Qt6::Core
        "-framework MediaPlayer" "-framework AppKit")
    target_link_libraries(${PROJECT_NAME} PRIVATE quemusic_media_mac)

    # macOS 应用生命周期（Dock 图标重开 / Cmd+Q 优雅退出）：同样是 Objective-C++，单独成库
    add_library(quemusic_app_mac STATIC
        cpp/platform/mac/MacAppLifecycle.h
        cpp/platform/mac/MacAppLifecycle.mm)
    target_compile_options(quemusic_app_mac PRIVATE "-fobjc-arc")
    target_link_libraries(quemusic_app_mac PUBLIC "-framework AppKit")
    target_link_libraries(${PROJECT_NAME} PRIVATE quemusic_app_mac)

    # macOS 托盘原生菜单（左键行为可配置后菜单只在弹出瞬间临时挂载）：同上单独成库
    add_library(quemusic_tray_mac STATIC
        cpp/platform/mac/MacTrayMenu.h
        cpp/platform/mac/MacTrayMenu.mm)
    target_compile_options(quemusic_tray_mac PRIVATE "-fobjc-arc")
    target_link_libraries(quemusic_tray_mac PUBLIC Qt6::Widgets "-framework AppKit")
    target_link_libraries(${PROJECT_NAME} PRIVATE quemusic_tray_mac)
elseif(TARGET Qt6::DBus)
    target_compile_definitions(${PROJECT_NAME} PRIVATE QUEMUSIC_HAS_MPRIS)
    target_link_libraries(${PROJECT_NAME} PRIVATE Qt6::DBus)
endif()

# 系统全局快捷键：按平台编译后端（facade 已随主目标编译，见 QUE_MUSIC_HOTKEY_SOURCES）
if(WIN32)
    # RegisterHotKey / UnregisterHotKey 在 user32，Qt 已链接，无需额外库
elseif(APPLE)
    # Carbon 热键后端是 Objective-C++，单独成库，避免影响主目标的 PCH
    add_library(quemusic_hotkey_mac STATIC
        cpp/platform/hotkeys/MacHotkeyBackend.h
        cpp/platform/hotkeys/MacHotkeyBackend.mm)
    target_include_directories(quemusic_hotkey_mac PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp/platform/hotkeys)
    target_compile_options(quemusic_hotkey_mac PRIVATE "-fobjc-arc")
    target_link_libraries(quemusic_hotkey_mac PUBLIC Qt6::Gui "-framework Carbon")
    target_link_libraries(${PROJECT_NAME} PRIVATE quemusic_hotkey_mac)
elseif(UNIX AND X11_FOUND)
    target_compile_definitions(${PROJECT_NAME} PRIVATE QUEMUSIC_HAS_X11)
    target_link_libraries(${PROJECT_NAME} PRIVATE X11::X11)
endif()

# Windows：SMTC 互操作（runtimeobject）与应用身份注册（COM / 注册表）
if(WIN32)
    # crypt32：WebDAV 密码用 DPAPI 加密存盘
    target_link_libraries(${PROJECT_NAME} PRIVATE runtimeobject ole32 shell32 advapi32 crypt32)

    # QWindowKit 的 DLL 输出在 _deps 下，需拷到 exe 同目录，否则运行时找不到 QWKCore/QWKQuick
    # （静态库已链进 exe，无需拷贝，见上方 QUEMUSIC_QWK_RUNTIME_COPY）
    if(QUEMUSIC_QWK_RUNTIME_COPY)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:QWindowKit::Core>
                    $<TARGET_FILE:QWindowKit::Quick>
                    $<TARGET_FILE_DIR:${PROJECT_NAME}>
            COMMENT "Copying QWindowKit runtime libraries next to the executable...")
    endif()

    # FFmpeg 运行库取 Qt 自带的那套（同版本，仓库不再携带 dll）；Debug 不跑 qt_deploy_runtime，这里补齐
    file(GLOB _qm_ffmpeg_runtime
        "${QT6_INSTALL_PREFIX}/bin/avcodec-*.dll"
        "${QT6_INSTALL_PREFIX}/bin/avformat-*.dll"
        "${QT6_INSTALL_PREFIX}/bin/avutil-*.dll"
        "${QT6_INSTALL_PREFIX}/bin/swresample-*.dll")
    if(_qm_ffmpeg_runtime)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_qm_ffmpeg_runtime}
                    $<TARGET_FILE_DIR:${PROJECT_NAME}>
            COMMENT "Copying FFmpeg runtime libraries from Qt...")
    endif()
endif()

# macOS 由 macdeployqt 部署；Debug 不部署 Qt 运行时
if(NOT APPLE AND NOT CMAKE_BUILD_TYPE MATCHES "^[Dd]ebug$")
    qt_deploy_runtime(${PROJECT_NAME})

    # MV 需要 QtMultimedia 的 FFmpeg 后端，不能再裁剪 ffmpegmediaplugin.dll / swscale

    # 托盘已改回 QtWidgets 原生实现，不再需要 Qt.labs.platform
    if(WIN32)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -rf
                    "$<TARGET_FILE_DIR:${PROJECT_NAME}>/qml/Qt/labs/platform"
            COMMAND ${CMAKE_COMMAND} -E rm -f
                    "$<TARGET_FILE_DIR:${PROJECT_NAME}>/Qt6LabsPlatform.dll"
            COMMENT "Removing unused Qt LabsPlatform plugin...")
    endif()
endif()




# 没啥用,暂时留着喵
# ---------------------------------------------------------------------------
# 安装规则（Linux 打包：Flatpak / AUR / AppImage 共用）
#
# 之前只把产物放在 build/bin，由各打包脚本手工拷贝；Flatpak 与 AUR 都要求
# `cmake --install` 能落到 ${CMAKE_INSTALL_PREFIX}，否则无法复用同一份
# 打包流程。这里只安装运行期必需的内容：
#   bin/QueMusic
#   share/applications/<app-id>.desktop
#   share/metainfo/<app-id>.metainfo.xml
#   share/icons/hicolor/<size>x<size>/apps/<app-id>.png  (16→512，由 packaging/make-icons.py 生成)
# QML 与资源都已编入 qrc，不需要额外安装 QML 文件。
# ---------------------------------------------------------------------------
include(GNUInstallDirs)

install(TARGETS ${PROJECT_NAME}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    BUNDLE DESTINATION .
)

if(UNIX AND NOT APPLE)
    set(QUE_MUSIC_APP_ID "io.github.BroNekoX.QueMusic")
    install(FILES packaging/linux/${QUE_MUSIC_APP_ID}.desktop
            DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES packaging/linux/${QUE_MUSIC_APP_ID}.metainfo.xml
            DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
    # freedesktop 图标：16→512 整套，由 packaging/make-icons.py linux 从设计稿生成。
    # 只装一个尺寸时，启动器/任务栏在其它 DPI 下只能放大或缩小，容易糊。
    foreach(_icon_size IN ITEMS 16 24 32 48 64 128 256 512)
        install(FILES resources/icons/${_icon_size}.png
                DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${_icon_size}x${_icon_size}/apps
                RENAME ${QUE_MUSIC_APP_ID}.png)
    endforeach()
endif()

