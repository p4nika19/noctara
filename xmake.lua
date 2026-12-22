set_project("noctara")
set_version("0.1.0", {build = "%Y%m%d"})
set_xmakever("3.0.0")

set_languages("c++23")
if is_plat("macosx") then
    set_toolchains("xcode")
else
    set_toolchains("clang")
end
set_policy("build.warning", true)

add_moduledirs("xmake/modules")
includes("xmake/rules/*.lua", "xmake/tasks/*.lua", "xmake/options.lua")

add_rules("mode.debug", "mode.release", "mode.releasedbg")
set_allowedmodes("debug", "release", "releasedbg", "tsan")
add_rules("plugin.compile_commands.autoupdate", {outputdir = "."})

-- xmake otherwise picks up a co-installed Qt 5 on Linux; Qt 6 is required.
if is_plat("linux") and not get_config("qt") then
    set_config("qt", "/usr/lib/qt6")
end

add_requires("doctest 2.4.x")
-- System libraries through pkg-config (see README for the distribution / Homebrew packages).
add_requires("pkgconfig::libcurl", {alias = "libcurl", system = true})
if is_plat("linux") then
    add_requires("pkgconfig::libproxy-1.0", {alias = "libproxy", system = true})
    add_requires("pkgconfig::libsecret-1", {alias = "libsecret", system = true})
    add_requires("pkgconfig::libpulse", {alias = "libpulse", system = true})
end
add_requires("pkgconfig::openssl", {alias = "openssl", system = true})
add_requires("pkgconfig::sqlite3", {alias = "sqlite3", system = true})
add_requires("pkgconfig::taglib", {alias = "taglib", system = true})
add_requires("pkgconfig::libxxhash", {alias = "xxhash", system = true})
add_requires("pkgconfig::simdjson", {alias = "simdjson", system = true})
add_requires("pkgconfig::libarchive", {alias = "libarchive", system = true})
add_requires("pkgconfig::libavformat", {alias = "avformat", system = true})
add_requires("pkgconfig::libavcodec", {alias = "avcodec", system = true})
add_requires("pkgconfig::libavutil", {alias = "avutil", system = true})
add_requires("pkgconfig::libswresample", {alias = "swresample", system = true})

if is_plat("linux") then
    -- Toolchain: mold for every link step on Linux.
    add_ldflags("-fuse-ld=mold", {force = true})
    add_shflags("-fuse-ld=mold", {force = true})
elseif is_plat("mingw") then
    -- MSYS2 CLANG64: Clang + lld (mold does not support PE/COFF).
    add_ldflags("-fuse-ld=lld", {force = true})
    add_shflags("-fuse-ld=lld", {force = true})
elseif is_plat("macosx") then
    -- Minimum macOS deployment target (Apple Silicon, Qt 6.12); the xcode toolchain turns this into -target.
    if not get_config("target_minver") then
        set_config("target_minver", "14.0")
    end
    -- Apple Clang / libc++ gates std::jthread and std::stop_token behind -fexperimental-library.
    add_cxflags("-fexperimental-library", {force = true})
    add_mxflags("-fexperimental-library", {force = true})
    add_ldflags("-fexperimental-library", {force = true})
end

add_defines("QT_NO_KEYWORDS", "QT_NO_CAST_FROM_ASCII", "QT_NO_CAST_TO_ASCII",
            "QT_NO_URL_CAST_FROM_STRING", "QT_USE_QSTRINGBUILDER")
add_defines("NOCTARA_VERSION=\"$(version)\"")
if is_plat("linux") then
    add_defines("NOCTARA_OS_LINUX=1")
elseif is_plat("macosx") then
    add_defines("NOCTARA_OS_MACOS=1")
elseif is_plat("windows", "mingw") then
    add_defines("NOCTARA_OS_WINDOWS=1", "WIN32_LEAN_AND_MEAN", "NOMINMAX", "UNICODE", "_UNICODE", "_WIN32_WINNT=0x0A00")
end
add_includedirs("src")
if has_config("trace") then
    add_defines("NOCTARA_TRACE=1")
end

if is_mode("release", "releasedbg") then
    set_optimize("fastest")
    if is_plat("macosx") then
        local cpu = get_config("march")
        if not cpu or cpu == "" or cpu == "x86-64-v3" then
            cpu = "apple-m1"
        end
        local flags = {"-mcpu=" .. cpu, "-fvisibility=hidden", "-fvisibility-inlines-hidden",
                       "-fstack-protector-strong", "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=2"}
        add_cxflags(flags, {force = true})
        add_mxflags(flags, {force = true})
        if is_mode("release") then
            add_cxflags("-fomit-frame-pointer", {force = true})
            add_mxflags("-fomit-frame-pointer", {force = true})
            set_symbols("hidden")
        else
            set_symbols("debug")
            add_cxflags("-fno-omit-frame-pointer", {force = true})
            add_mxflags("-fno-omit-frame-pointer", {force = true})
        end
        add_ldflags("-Wl,-dead_strip", {force = true})
        if has_config("lto") then
            add_cxflags("-flto=thin", {force = true})
            add_mxflags("-flto=thin", {force = true})
            add_ldflags("-flto=thin", {force = true})
        end
    elseif is_plat("windows", "mingw") then
        add_cxflags("-march=" .. (get_config("march") or "x86-64-v3"),
                    "-fvisibility=hidden", "-fvisibility-inlines-hidden",
                    "-fstack-protector-strong", "-ffunction-sections", "-fdata-sections", {force = true})
        if is_mode("release") then
            add_cxflags("-fomit-frame-pointer", {force = true})
            set_symbols("hidden")
        else
            set_symbols("debug")
            add_cxflags("-fno-omit-frame-pointer", {force = true})
        end
        add_ldflags("-Wl,--gc-sections", "-Wl,--nxcompat", "-Wl,--dynamicbase", "-Wl,--high-entropy-va", {force = true})
        if has_config("lto") then
            add_cxflags("-flto=thin", {force = true})
            add_ldflags("-flto=thin", {force = true})
        end
    else
        add_cxflags("-march=" .. (get_config("march") or "x86-64-v3"), "-fno-plt", "-fno-semantic-interposition",
                    "-fvisibility=hidden", "-fvisibility-inlines-hidden",
                    "-fstack-protector-strong", "-fcf-protection=full",
                    "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=3", "-fPIE", {force = true})
        if is_mode("release") then
            add_cxflags("-fomit-frame-pointer", {force = true})
            set_symbols("hidden")
        else
            set_symbols("debug")
            add_cxflags("-fno-omit-frame-pointer", {force = true})
        end
        add_ldflags("-pie", "-Wl,--gc-sections", "-Wl,-O2", "-Wl,--as-needed",
                    "-Wl,-z,relro,-z,now", {force = true})
        add_cxflags("-ffunction-sections", "-fdata-sections", {force = true})
        if has_config("lto") then
            add_cxflags("-flto=thin", {force = true})
            add_ldflags("-flto=thin", {force = true})
        end
    end
    if get_config("pgo") == "generate" then
        add_cxflags("-fprofile-generate=build/pgo", {force = true})
        add_ldflags("-fprofile-generate=build/pgo", {force = true})
    elseif get_config("pgo") == "use" then
        -- The option stays set after `xmake pgo`: a function edited since profiling must not fail the -Werror build
        -- ("control flow change detected (hash mismatch)", -Wbackend-plugin); its stale counts are simply dropped.
        add_cxflags("-fprofile-use=build/pgo/noctara.profdata", "-Wno-profile-instr-unprofiled",
                    "-mllvm=-no-pgo-warn-mismatch", {force = true})
    end
elseif is_mode("debug") then
    set_symbols("debug")
    add_cxflags("-Og", "-g3", "-fno-omit-frame-pointer", {force = true})
    if is_plat("macosx") then
        add_mxflags("-Og", "-g3", "-fno-omit-frame-pointer", {force = true})
    end
    if has_config("sanitizers") and not is_plat("windows", "mingw") then
        add_cxflags("-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", {force = true})
        if is_plat("macosx") then
            add_mxflags("-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", {force = true})
        end
        add_ldflags("-fsanitize=address,undefined", {force = true})
    end
elseif is_mode("tsan") then
    set_symbols("debug")
    set_policy("build.sanitizer.thread", true)
    add_cxflags("-O1", "-g", "-fno-omit-frame-pointer", {force = true})
end

-- Strict diagnostics applied to project sources only (not moc/rcc output).
-- -Wuseless-cast is GCC-only; clang has no equivalent and rejects the flag.
STRICT_WARNINGS = {
    "-Wall", "-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion",
    "-Wold-style-cast", "-Wnon-virtual-dtor", "-Woverloaded-virtual", "-Wcast-align",
    "-Wnull-dereference", "-Wdouble-promotion", "-Wformat=2", "-Wimplicit-fallthrough",
    "-Wunused", "-Wmisleading-indentation", "-Wdeprecated", "-Wextra-semi",
    "-Wzero-as-null-pointer-constant", "-Wthread-safety",
}
OBJC_STRICT_WARNINGS = {
    "-std=c++23", "-fobjc-arc",
    "-Wall", "-Wextra", "-Wshadow", "-Wconversion", "-Wsign-conversion",
    "-Wnon-virtual-dtor", "-Woverloaded-virtual", "-Wcast-align",
    "-Wnull-dereference", "-Wdouble-promotion", "-Wformat=2", "-Wimplicit-fallthrough",
    "-Wunused", "-Wmisleading-indentation", "-Wdeprecated", "-Wextra-semi",
    "-Wthread-safety",
}
if has_config("werror") or (is_mode("release") and has_config("release_werror")) then
    table.insert(STRICT_WARNINGS, "-Werror")
    table.insert(OBJC_STRICT_WARNINGS, "-Werror")
end

-- Apple system frameworks used by Noctara's macOS platform backends.
local MACOS_FRAMEWORKS = is_plat("macosx") and {
    "Foundation", "CoreFoundation", "AppKit", "IOKit", "Metal",
    "Network", "CFNetwork", "Security", "MediaPlayer", "CoreAudio", "Carbon", "UserNotifications",
} or {}

-- Windows system libraries linked by Noctara's Windows platform backends (MSYS2 CLANG64).
local WIN_SYSLINKS = is_plat("windows", "mingw") and {
    "ws2_32", "winhttp", "iphlpapi", "advapi32", "crypt32", "user32",
    "shell32", "ole32", "oleaut32", "uuid", "runtimeobject", "dwmapi", "opengl32", "gdi32", "mmdevapi",
} or {}

local function qt_with_linux(base, linux_only)
    local result = {}
    for _, fw in ipairs(base) do table.insert(result, fw) end
    if is_plat("linux") then
        for _, fw in ipairs(linux_only or {}) do table.insert(result, fw) end
    end
    return result
end

-- Declares a static library for one module under src/<name>.
-- Only headers that declare Q_OBJECT/Q_GADGET/Q_NAMESPACE are passed to moc.
-- Platform-specific files use *_linux.cpp, *_macos.cpp / *_macos.mm, *_win.cpp suffixes.
function noctara_module(name, opts)
    target("noctara_" .. name)
        set_kind("static")
        add_rules("qt.static", "noctara.qtfix", "noctara.moc")
        add_frameworks(table.unpack(opts.qt or {"QtCore"}))
        if is_plat("macosx") and opts.macos_frameworks then
            add_frameworks(table.unpack(opts.macos_frameworks))
        end
        if is_plat("windows", "mingw") and opts.win_syslinks then
            add_syslinks(table.unpack(opts.win_syslinks))
        end
        add_deps(table.unpack(opts.deps or {}))
        add_packages(table.unpack(opts.packages or {}))
        add_files("src/" .. name .. "/**.cpp|**_linux.cpp|**_macos.cpp|**_win.cpp", {cxxflags = STRICT_WARNINGS})
        on_load(function (target)
            local moddir = path.join(os.projectdir(), "src", name)
            if target:is_plat("linux") then
                local files = os.files(path.join(moddir, "**_linux.cpp"))
                if #files > 0 then
                    target:add("files", files, {cxxflags = STRICT_WARNINGS})
                end
            elseif target:is_plat("macosx") then
                local cpp = os.files(path.join(moddir, "**_macos.cpp"))
                if #cpp > 0 then
                    target:add("files", cpp, {cxxflags = STRICT_WARNINGS})
                end
                local mm = os.files(path.join(moddir, "**_macos.mm"))
                if #mm > 0 then
                    target:add("files", mm, {mxxflags = OBJC_STRICT_WARNINGS})
                end
            elseif target:is_plat("windows", "mingw") then
                local files = os.files(path.join(moddir, "**_win.cpp"))
                if #files > 0 then
                    target:add("files", files, {cxxflags = STRICT_WARNINGS})
                end
            end
            for _, header in ipairs(os.files(path.join(moddir, "**.hpp"))) do
                local base = path.basename(header)
                local skip = ((base:endswith("_linux") or base == "Mpris" or base == "OtherPlayers")
                        and not target:is_plat("linux"))
                    or (base:endswith("_macos") and not target:is_plat("macosx"))
                    or (base:endswith("_win") and not target:is_plat("windows", "mingw"))
                if not skip then
                    local content = io.readfile(header)
                    if content:find("Q_OBJECT") or content:find("Q_GADGET") or content:find("Q_NAMESPACE") then
                        target:add("files", header, {rules = {"noctara.moc", override = true}})
                    end
                end
            end
        end)
        if opts.extra then opts.extra() end
    target_end()
end

noctara_module("core", {qt = {"QtCore"}, win_syslinks = {"ws2_32"}})
noctara_module("settings", {qt = {"QtCore", "QtConcurrent"}, deps = {"noctara_core"}})
noctara_module("i18n", {qt = {"QtCore"}, deps = {"noctara_core", "noctara_settings"}})
noctara_module("theme", {qt = {"QtCore", "QtGui", "QtConcurrent"}, deps = {"noctara_core", "noctara_settings"}})
noctara_module("gfx", {qt = qt_with_linux({"QtCore", "QtGui", "QtQuick"}, {"QtDBus"}),
    macos_frameworks = {"Metal", "Foundation", "IOKit", "CoreFoundation"},
    win_syslinks = {"opengl32", "gdi32", "user32"},
    deps = {"noctara_core", "noctara_settings"}})
noctara_module("net", {qt = qt_with_linux({"QtCore", "QtConcurrent"}, {"QtDBus"}),
    macos_frameworks = {"Network", "CFNetwork", "CoreFoundation", "Foundation"},
    win_syslinks = {"ws2_32", "winhttp", "iphlpapi", "ole32", "uuid"},
    deps = {"noctara_core", "noctara_settings"},
    packages = is_plat("linux") and {"libcurl", "libproxy"} or {"libcurl"}, extra = function ()
        -- The transport needs TLS and HTTP/2 from libcurl; refuse to build against a libcurl without them.
        on_config(function (target)
            local features = os.iorunv("pkg-config", {"--variable=supported_features", "libcurl"}) or ""
            for _, required in ipairs({"SSL", "HTTP2", "IPv6"}) do
                if not features:find(required, 1, true) then
                    raise("libcurl lacks the required feature %s (has: %s)", required, features:trim())
                end
            end
        end)
    end})
noctara_module("cache", {qt = {"QtCore", "QtGui", "QtConcurrent"},
    deps = {"noctara_core", "noctara_settings", "noctara_net"}, packages = {"taglib", "xxhash"}})
noctara_module("api", {qt = {"QtCore", "QtConcurrent"}, deps = {"noctara_core", "noctara_settings", "noctara_net", "noctara_cache"},
    packages = {"simdjson"}})
noctara_module("models", {qt = {"QtCore"}, deps = {"noctara_core", "noctara_api"}})
-- Native playback: FFmpeg decodes what StreamSource reads from the audio cache; Qt Multimedia is the device.
noctara_module("media", {qt = qt_with_linux({"QtCore", "QtGui", "QtMultimedia"}, {"QtDBus"}),
    macos_frameworks = {"MediaPlayer", "Foundation", "AppKit"},
    win_syslinks = {"ole32", "oleaut32", "uuid", "runtimeobject"},
    deps = {"noctara_core", "noctara_settings", "noctara_cache", "noctara_api", "noctara_models"},
    packages = {"avformat", "avcodec", "avutil", "swresample"}})
-- Protected playback: the castlabs Electron helper's host process, IPC and playback backend.
noctara_module("drm", {qt = {"QtCore", "QtNetwork"},
    macos_frameworks = {"CoreAudio", "Foundation", "AppKit"},
    win_syslinks = {"mmdevapi", "ole32", "uuid"},
    deps = {"noctara_core", "noctara_settings", "noctara_i18n", "noctara_net",
            "noctara_cache", "noctara_api", "noctara_media"},
    packages = is_plat("linux") and {"libarchive", "libpulse"} or {"libarchive"}})
-- Google Cast / Chromecast: mDNS discovery, CastV2 TLS client, LAN HTTP media bridge and playback backend.
noctara_module("cast", {qt = {"QtCore", "QtNetwork"},
    deps = {"noctara_core", "noctara_settings", "noctara_i18n", "noctara_net", "noctara_cache", "noctara_api", "noctara_media"},
    packages = {"avformat", "avcodec", "avutil", "swresample"}})
noctara_module("auth", {qt = qt_with_linux({"QtCore", "QtConcurrent"}, {"QtDBus"}),
    macos_frameworks = {"Security", "CoreFoundation", "Foundation"},
    win_syslinks = {"advapi32", "crypt32"},
    deps = {"noctara_core"},
    packages = is_plat("linux") and {"libsecret", "openssl", "sqlite3"} or {"openssl", "sqlite3"}})
noctara_module("ui", {qt = qt_with_linux({"QtCore", "QtGui", "QtQml", "QtQuick", "QtSvg", "QtMultimedia", "QtWidgets"}, {"QtDBus"}),
    macos_frameworks = {"Carbon", "UserNotifications", "AppKit", "Foundation"},
    win_syslinks = {"user32", "shell32", "dwmapi"},
    deps = {"noctara_core", "noctara_settings", "noctara_i18n", "noctara_theme", "noctara_gfx", "noctara_net",
            "noctara_cache", "noctara_api", "noctara_models", "noctara_media", "noctara_drm", "noctara_cast", "noctara_auth"}})

-- On macOS and Windows/MinGW, qt.quickapp runs macdeployqt/windeployqt on every build (even for tests).
-- qt.console loads the exact same Qt libraries without auto-bundling; scripts/package-*.sh handles deployment.
local APP_QT_RULE = is_plat("macosx", "windows", "mingw") and "qt.console" or "qt.quickapp"
local APP_QT_FRAMEWORKS = qt_with_linux(
    {"QtCore", "QtGui", "QtQml", "QtQuick", "QtSvg", "QtMultimedia", "QtWidgets", "QtNetwork"}, {"QtDBus"})

target("noctara")
    set_kind("binary")
    add_rules(APP_QT_RULE, "noctara.qtfix", "noctara.qsb", "noctara.lrelease", "noctara.qrcgen")
    add_frameworks(table.unpack(table.join(APP_QT_FRAMEWORKS, MACOS_FRAMEWORKS)))
    if #WIN_SYSLINKS > 0 then
        add_syslinks(table.unpack(WIN_SYSLINKS))
    end
    if is_plat("windows", "mingw") then
        if is_mode("release", "releasedbg") then
            add_ldflags("-mwindows", {force = true})
        end
        if os.isfile("resources/app/noctara.rc") then
            add_files("resources/app/noctara.rc")
        end
    end
    add_deps("noctara_ui")
    add_files("src/app/*.cpp", {cxxflags = STRICT_WARNINGS})
    add_files("resources/shaders/*.vert", "resources/shaders/*.frag")
    add_files("translations/*.ts", {rules = {"noctara.lrelease", override = true}})
    set_values("noctara.qrc", {
        {name = "qml",   prefix = "/qml",   root = "src/qml",          patterns = {"**.qml", "**.js"}},
        {name = "fonts", prefix = "/fonts", root = "resources/fonts",  patterns = {"*.ttf", "licenses/*.txt"}},
        {name = "icons", prefix = "/icons", root = "resources/icons",  patterns = {"*.svg"}},
        {name = "data",  prefix = "/data",  root = "resources/data",   patterns = {"*.json", "*.toml"}},
        {name = "app",   prefix = "/app",   root = "resources/app",    patterns = {"*.svg"}},
    })
    after_build(function (target)
        -- Keep a stable path for tasks and docs regardless of mode.
        local ext = target:is_plat("windows", "mingw") and ".exe" or ""
        os.cp(target:targetfile(), path.join(os.projectdir(), "build", "noctara" .. ext))
    end)

-- Prints the settings schema as Markdown; used by the docs-config task and CI sync check.
target("noctara-schema-doc")
    set_kind("binary")
    set_default(false)
    add_rules("qt.console", "noctara.qtfix")
    add_frameworks("QtCore")
    if #WIN_SYSLINKS > 0 then
        add_syslinks("ws2_32")
    end
    add_deps("noctara_settings")
    add_files("tools/schema_doc.cpp", {cxxflags = STRICT_WARNINGS})

-- Timings of the hot paths for docs/performance.md (run a release build).
target("noctara-bench")
    set_kind("binary")
    set_default(false)
    add_rules(APP_QT_RULE, "noctara.qtfix")
    add_frameworks(table.unpack(table.join(APP_QT_FRAMEWORKS, MACOS_FRAMEWORKS)))
    if #WIN_SYSLINKS > 0 then
        add_syslinks(table.unpack(WIN_SYSLINKS))
    end
    add_deps("noctara_ui")
    add_files("bench/*.cpp", {cxxflags = STRICT_WARNINGS})
target_end()

-- The protected-player helper's stand-in for the drm tests (QtCore only, so it starts fast under sanitizers).
target("noctara-mock-drm-helper")
    set_kind("binary")
    set_default(false)
    add_rules("qt.console", "noctara.qtfix")
    add_frameworks("QtCore")
    add_files("tests/mock-drm-helper/main.cpp", "src/drm/Protocol.cpp", {cxxflags = STRICT_WARNINGS})
target_end()

target("noctara-tests")
    set_kind("binary")
    set_default(false)
    add_rules(APP_QT_RULE, "noctara.qtfix", "noctara.lrelease")
    add_frameworks(table.unpack(table.join(APP_QT_FRAMEWORKS, {"QtTest"}, MACOS_FRAMEWORKS)))
    if #WIN_SYSLINKS > 0 then
        add_syslinks(table.unpack(WIN_SYSLINKS))
        add_syslinks("dbghelp")
    end
    add_deps("noctara_ui", "noctara-mock-drm-helper")
    add_packages("doctest", "openssl")
    add_files("tests/**.cpp|mock-drm-helper/*.cpp", {cxxflags = STRICT_WARNINGS})
    add_defines("NOCTARA_SOURCE_DIR=\"" .. os.projectdir():gsub("\\", "/") .. "\"")
    add_files("translations/*.ts", {rules = {"noctara.lrelease", override = true}})
    add_tests("all", {runargs = {}})
