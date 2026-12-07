set_xmakever("3.0.9")
set_project("lilia")

local project_version = os.getenv("PIXI_PROJECT_VERSION")
if not project_version then
    raise("this project reads its version from Pixi: use `pixi run xmake ...` or develop inside `pixi shell`")
end
set_version(project_version)

-- use releasedbg for development builds, ship with release
add_rules("mode.release", "mode.releasedbg")

set_languages("cxxlatest")

option("sanitizers")
    set_default(false)
    set_showmenu(true)
option_end()

if has_config("sanitizers") then
    if not is_plat("linux") then
        raise("the sanitizer configuration is supported on Linux only")
    end
    add_cxxflags("-fsanitize=address,undefined", "-fno-omit-frame-pointer", {tools = {"gcc", "gxx"}, force = true})
    add_ldflags("-fsanitize=address,undefined", {tools = {"gcc", "gxx"}, force = true})
end

local contract_semantic = "enforce"
if is_mode("release") then
    contract_semantic = "ignore"
end

-- Enable reflection, contracts, and strict warnings on gcc 16+
-- (-Wno-maybe-uninitialized avoids GCC false positives in coroutine frames under -O2/-O3.)
add_cxxflags(
    "-freflection",
    "-fcontracts",
    "-fcontract-evaluation-semantic=" .. contract_semantic,
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wno-missing-field-initializers",
    "-Wno-maybe-uninitialized",
    {tools = {"gcc", "gxx"}, force = true})

-- Link with lld from the Pixi environment; it is several times faster than GNU
-- ld on lilia's large debug builds. See pixi.toml for why not mold.
add_ldflags("-fuse-ld=lld", {tools = {"gcc", "gxx"}, force = true})

-- The toolchain and the C dependencies both come from the Pixi environment, so
-- every xmake invocation has to happen under `pixi run`. The script scope has no
-- error primitives, hence the option below rather than a plain check here.
local conda_prefix = os.getenv("CONDA_PREFIX") or ""

option("__pixi_environment")
    set_showmenu(false)
    on_check(function (option)
        if not os.getenv("CONDA_PREFIX") then
            raise("this project builds inside its Pixi environment: use `pixi run build`, or `pixi run xmake ...`")
        end
        option:enable(true)
    end)
option_end()

if is_host("windows") then
    -- Force GCC until static reflection is available on the native Windows
    -- toolchains. That means Xmake's `mingw` platform rather than `windows`:
    -- the latter assumes MSVC library naming (foo.lib), so link detection fails
    -- for any C++ package Xmake builds from source (libfoo.a). This is only a
    -- default -- `xmake f -p windows` still overrides it.
    set_defaultplat("mingw")

    -- conda-forge lays the mingw sysroot out under <prefix>/Library.
    local mingw_root = path.join(conda_prefix, "Library")
    set_toolchains("mingw", {mingw = mingw_root})
    set_config("mingw", mingw_root)
end

if is_os("windows") then
    -- conda-forge GCC 16.2 searches sysroot/lib for startup objects, but its
    -- MinGW CRT package installs them in sysroot/usr/lib. -B also supplies
    -- the corresponding library search path to the linker.
    add_ldflags("-B" .. path.join(conda_prefix, "Library", "x86_64-w64-mingw32", "sysroot", "usr", "lib") .. "/",
        {tools = {"gcc", "gxx"}, force = true})
    add_defines("_CRT_SECURE_NO_WARNINGS")
    add_defines("WIN32_LEAN_AND_MEAN", "NOGDI", "UNICODE", "_UNICODE", "NOMINMAX", "_WINDOWS")
    -- set_policy("build.optimization.lto", true)
else
    -- The shared libraries resolved out of the Pixi environment are not on the
    -- system loader path, so record it in the binary the way conda's own
    -- activation scripts do. Windows has no rpath; it finds the DLLs through
    -- the PATH entry Pixi activation adds.
    add_rpathdirs(path.join(conda_prefix, "lib"))
end

add_repositories("loia-pinned xmake", {rootdir = os.scriptdir()})
add_moduledirs("xmake/modules")

option("__pixi_package_manager")
    set_showmenu(false)
    on_check(function (option)
        import("package.manager.pixi.register")()
        option:enable(true)
    end)
option_end()

includes("xmake/rules/*.lua")
add_rules("ci.test-output")

add_includedirs(".")

includes("*/xmake.lua")
