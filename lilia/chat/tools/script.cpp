#include "script.h"

#include <chrono>
#include <csignal>
#include <format>
#include <fstream>
#include <mutex>
#include <set>

#ifdef __linux__
#include <unistd.h>
#endif

#include <uv.h>

#include <lighter/async/io/process.h>
#include <lighter/async/runtime/when.h>

#include <lilia/async.h>
#include <lilia/json.h>
#include <lilia/net/codec.h>
#include <lilia/text.h>

namespace lilia::chat {
using namespace lighter::types;
namespace {
constexpr usize k_output_bytes = 4096;
constexpr usize k_workspace_bytes = 24 << 20;
constexpr usize k_protocol_bytes = 48 << 20;
std::mutex runs_mutex;
std::set<std::filesystem::path> running;

struct RunSlot {
    std::filesystem::path workspace;
    ~RunSlot() {
        std::lock_guard lock(runs_mutex);
        running.erase(workspace);
    }
};

struct SnapshotCleanup {
    std::filesystem::path path;
    ~SnapshotCleanup() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

// Only a bounded tmpfs is writable by the script. The host imports a validated,
// bounded snapshot after exit; scripts never mount the persistent directory writable.
constexpr auto k_runner = R"PY(
import base64, ctypes, errno, json, os, pathlib, resource, shutil, subprocess, sys, threading
root = pathlib.Path('/workspace')
shutil.copytree('/seed', root, dirs_exist_ok=True, symlinks=True)
lib = ctypes.CDLL('libseccomp.so.2')
lib.seccomp_init.argtypes = [ctypes.c_uint32]
lib.seccomp_init.restype = ctypes.c_void_p
lib.seccomp_syscall_resolve_name.argtypes = [ctypes.c_char_p]
lib.seccomp_rule_add.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_int, ctypes.c_uint]
lib.seccomp_load.argtypes = [ctypes.c_void_p]
lib.seccomp_release.argtypes = [ctypes.c_void_p]
ctx = lib.seccomp_init(0x7fff0000)
if not ctx:
    raise RuntimeError('seccomp init failed')
for name in [b'socket', b'socketpair', b'io_uring_setup', b'memfd_create']:
    nr = lib.seccomp_syscall_resolve_name(name)
    if nr >= 0 and lib.seccomp_rule_add(ctx, 0x50000 | errno.EPERM, nr, 0):
        raise RuntimeError('seccomp restriction failed')
if lib.seccomp_load(ctx):
    raise RuntimeError('seccomp load failed')
lib.seccomp_release(ctx)
def preexec():
    resource.setrlimit(resource.RLIMIT_AS, (128 * 1024 * 1024, 128 * 1024 * 1024))
    resource.setrlimit(resource.RLIMIT_DATA, (64 * 1024 * 1024, 64 * 1024 * 1024))
    resource.setrlimit(resource.RLIMIT_FSIZE, (8 * 1024 * 1024, 8 * 1024 * 1024))
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
command = ['/usr/bin/python3', '-I', '-B', '-c', sys.argv[2]] if sys.argv[1] == 'python' else ['/bin/sh', '-c', sys.argv[2]]
p = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, preexec_fn=preexec)
streams = [bytearray(), bytearray()]
truncated = [False, False]
def drain(pipe, index):
    while chunk := pipe.read(4096):
        remaining = 4096 - len(streams[index])
        streams[index].extend(chunk[:remaining])
        truncated[index] |= len(chunk) > remaining
threads = [threading.Thread(target=drain, args=(pipe, i)) for i, pipe in enumerate([p.stdout, p.stderr])]
for thread in threads:
    thread.start()
status = p.wait()
for thread in threads:
    thread.join()
files = []
total = 0
for path in root.rglob('*'):
    if path.is_symlink() or not path.is_file():
        continue
    data = path.read_bytes()
    total += len(data)
    if total > 25165824 or len(files) + 1 > 256:
        raise RuntimeError('workspace quota exceeded')
    files.append({'path': str(path.relative_to(root)), 'data': base64.b64encode(data).decode('ascii')})
for chunk in json.JSONEncoder(ensure_ascii=True).iterencode({'status': status, 'out': streams[0].decode('utf-8', 'replace'), 'err': streams[1].decode('utf-8', 'replace'), 'truncated': any(truncated), 'files': files}):
    sys.stdout.write(chunk)
)PY";

struct Cleanup {
    lighter::Process &process;
    ~Cleanup() { std::ignore = process.kill_tree(SIGKILL); }
};

lighter::Task<> drain(lighter::Pipe &pipe, std::string &output, bool &truncated, usize limit) {
    for (;;) {
        auto chunk = co_await pipe.read();
        if (!chunk || chunk->empty()) co_return;
        const auto remaining = limit - output.size();
        output.append(chunk->substr(0, remaining));
        truncated |= chunk->size() > remaining;
    }
}

lighter::Task<> wait_for_exit(lighter::Process &process, lighter::Process::ExitStatus &status) {
    auto result = co_await process.wait();
    if (result) status = *result;
    // Kill descendants even when their parent exited successfully with pipes open.
    std::ignore = process.kill_tree(SIGKILL);
}

lighter::Task<> collect(lighter::Process::SpawnResult &child, std::string &out, std::string &err, bool &truncated,
                        lighter::Process::ExitStatus &status) {
    std::ignore = co_await lighter::WhenAll(drain(child.stdout_pipe, out, truncated, k_protocol_bytes),
                                            drain(child.stderr_pipe, err, truncated, k_output_bytes), wait_for_exit(child.proc, status));
}
} // namespace

bool script_available(const std::filesystem::path &sandbox) {
#ifdef __linux__
    return getuid() != 0 && geteuid() != 0 && std::filesystem::exists(sandbox) && std::filesystem::exists("/usr/bin/prlimit");
#else
    (void) sandbox;
    return false;
#endif
}

lighter::Task<std::string> run_script(std::filesystem::path workspace, std::string language, std::string code,
                                      std::filesystem::path sandbox) {
    if (language != "python" && language != "shell") co_return "language 必须是 python 或 shell。";
    if (code.empty() || code.size() > 16384 || code.contains('\0')) co_return "code 必须为 1..16384 字节且不能包含 NUL。";
    if (!script_available(sandbox)) co_return "run_script 不可用：需要 Linux、Bubblewrap 和 prlimit；未执行脚本。";
    std::error_code error;
    std::filesystem::create_directories(workspace, error);
    if (error) co_return "无法创建脚本工作目录。";
    workspace = std::filesystem::canonical(workspace, error);
    if (error || workspace == workspace.root_path()) co_return "无法解析脚本工作目录。";
    {
        std::lock_guard lock(runs_mutex);
        if (running.size() >= 2 || !running.insert(workspace).second) co_return "脚本执行繁忙，请稍后重试。";
    }
    RunSlot slot{workspace};
    usize bytes = 0, entries = 0;
    auto iter = std::filesystem::recursive_directory_iterator(workspace, error);
    if (error) co_return "无法读取脚本工作目录。";
    for (const auto &entry : iter) {
        if (++entries > 256 || entry.is_symlink(error) || error || (!entry.is_directory(error) && !entry.is_regular_file(error)) || error)
            co_return "脚本工作目录含不支持的文件或超过配额。";
        if (entry.is_regular_file(error) && !error) {
            const auto sz = entry.file_size(error);
            if (error) co_return "无法读取脚本工作目录文件大小。";
            bytes += static_cast<usize>(sz);
        }
        if (bytes > k_workspace_bytes) co_return "脚本工作目录超过 24 MiB 配额。";
    }

    lighter::Process::Options options;
    options.file = sandbox.string();
    options.cwd = workspace.string();
    options.env = {"PATH=/usr/bin:/bin", "LANG=C.UTF-8", "HOME=/workspace", "TMPDIR=/workspace"};
    options.creation.process_group = true;
    options.creation.windows_hide = true;
    options.streams = {lighter::Process::Stdio::ignore(), lighter::Process::Stdio::pipe(false, true),
                       lighter::Process::Stdio::pipe(false, true)};
    options.args = {
        options.file, "--unshare-all", "--unshare-user", "--unshare-net", "--die-with-parent", "--new-session",           "--cap-drop",
        "ALL",        "--ro-bind",     "/usr",           "/usr",          "--disable-userns",  "--assert-userns-disabled"};
    for (const auto *path : {"/bin", "/lib", "/lib64"}) {
        if (std::filesystem::exists(path)) options.args.insert(options.args.end(), {"--ro-bind", path, path});
    }
    options.args.insert(options.args.end(), {"--proc",
                                             "/proc",
                                             "--remount-ro",
                                             "/proc",
                                             "--dev",
                                             "/dev",
                                             "--ro-bind",
                                             workspace.string(),
                                             "/seed",
                                             "--size",
                                             "33554432",
                                             "--tmpfs",
                                             "/workspace",
                                             "--size",
                                             "1048576",
                                             "--tmpfs",
                                             "/dev/shm",
                                             "--remount-ro",
                                             "/dev",
                                             "--chdir",
                                             "/workspace",
                                             "--remount-ro",
                                             "/",
                                             "--",
                                             "/usr/bin/prlimit",
                                             "--as=134217728",
                                             "--data=67108864",
                                             "--fsize=8388608",
                                             "--cpu=10",
                                             "--nofile=64",
                                             "--nproc=64",
                                             "--core=0",
                                             "--"});
    options.args.insert(options.args.end(), {"/usr/bin/python3", "-I", "-B", "-c", k_runner, std::move(language), std::move(code)});
    auto child = lighter::Process::spawn(options);
    if (!child) co_return "脚本沙箱启动失败；未执行脚本。";
    Cleanup cleanup{child->proc};
    std::string out, err;
    bool truncated = false;
    lighter::Process::ExitStatus status{-1, 0};
    const bool completed = co_await with_timeout(collect(*child, out, err, truncated, status), std::chrono::seconds(12));
    if (!completed) std::ignore = child->proc.kill_tree(SIGKILL);
    if (completed && status.status == 0 && !truncated) {
        auto result = glz::read_json<glz::generic>(out);
        if (!result) co_return "脚本返回无效结果；工作目录未保存。";
        const auto *files = field(*result, "files");
        if (!files || !files->is_array() || files->get_array().size() > 256) co_return "脚本快照无效。";
        std::vector<std::pair<std::filesystem::path, std::string>> snapshot;
        std::set<std::filesystem::path> paths;
        bytes = 0;
        const auto *exit = field(*result, "status");
        if (!exit || !exit->is_number() || exit->get_number() < -128 || exit->get_number() > 255) co_return "脚本返回无效退出状态。";
        for (const auto &file : files->get_array()) {
            const std::filesystem::path path(string_field(file, "path"));
            auto data = net::base64_decode(string_field(file, "data"));
            if (path.empty() || path.is_absolute() || path.has_root_path() || path.string().size() > 4096 || !data)
                co_return "脚本快照路径无效。";
            for (const auto &part : path)
                if (part == ".." || part == ".") co_return "脚本快照路径无效。";
            bytes += data->size();
            if (bytes > k_workspace_bytes) co_return "脚本快照超过配额。";
            for (auto part = path; !part.empty(); part = part.parent_path()) paths.insert(part);
            if (paths.size() > 256) co_return "脚本快照超过文件数量配额。";
            snapshot.emplace_back(path, std::move(*data));
        }
        // Build the complete snapshot before replacing the reserved canonical
        // workspace. The sandbox cannot access these sibling directories.
        const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const auto staged = workspace.parent_path() / (workspace.filename().string() + ".snapshot-" + suffix);
        const auto backup = workspace.parent_path() / (workspace.filename().string() + ".backup-" + suffix);
        if (!std::filesystem::create_directory(staged, error) || error) co_return "脚本快照保存失败。";
        SnapshotCleanup staged_cleanup{staged};
        for (const auto &[path, data] : snapshot) {
            std::filesystem::create_directories((staged / path).parent_path(), error);
            if (error) co_return "脚本快照保存失败。";
            std::ofstream file(staged / path, std::ios::binary);
            file.write(data.data(), static_cast<std::streamsize>(data.size()));
            file.close();
            if (!file) co_return "脚本快照保存失败。";
        }
        std::filesystem::rename(workspace, backup, error);
        if (error) co_return "脚本快照保存失败。";
        std::filesystem::rename(staged, workspace, error);
        if (error) {
            std::filesystem::rename(backup, workspace, error);
            co_return "脚本快照保存失败。";
        }
        SnapshotCleanup backup_cleanup{backup};
        const auto exit_code = static_cast<i32>(exit->get_number());
        co_return std::format("exit={} signal={} timeout=false truncated={}\nstdout:\n{}\nstderr:\n{}", exit_code < 0 ? -1 : exit_code,
                              exit_code < 0 ? -exit_code : 0, bool_field(*result, "truncated"),
                              bounded_utf8(string_field(*result, "out"), k_output_bytes),
                              bounded_utf8(string_field(*result, "err"), k_output_bytes));
    }
    co_return std::format("exit={} signal={} timeout={} truncated={}\nstdout:\n{}\nstderr:\n{}", status.status, status.term_signal,
                          !completed, truncated, bounded_utf8(out, k_output_bytes), bounded_utf8(err, k_output_bytes));
}
} // namespace lilia::chat
