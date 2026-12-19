# 检测操作系统并自动选择预设
os := `uname -s`
preset := if os == "Darwin" { "mac-clang-release" } else if os == "Linux" { "linux-gcc-release" } else { "win-llvm-mingw-release" }

# 首次使用：拉取子模块，just setup
setup:
    git submodule update --init --recursive

# 维护用：从 Qt 自带 dll 重新生成 ffmpeg/lib 导入库（正常构建无需运行）
ffmpeg:
    powershell -ExecutionPolicy Bypass -File cmake/fetch_ffmpeg.ps1

# 默认构建命令：just b
b:
    cmake --preset {{preset}}
    cmake --build build/{{preset}} -j 8

# 运行程序：just r
[macos]
r: b
    ./build/{{preset}}/bin/QueMusic.app/Contents/MacOS/QueMusic

[linux]
r: b
    ./build/{{preset}}/bin/QueMusic

[windows]
r: b
    ./build/{{preset}}/bin/QueMusic.exe

# Mac专用：打包成 .app 方便分发
mac-bundle: b
    macdeployqt ./build/{{preset}}/bin/QueMusic.app -dmg
    @echo "打包完成，DMG文件在 build/{{preset}}/bin/ 目录下"

# 清理编译文件
clean:
    rm -rf build/