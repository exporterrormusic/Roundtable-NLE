/* OmniShotDetector — AI scene cut detection via OmniShotCut subprocess.
 * No Qt dependency — pure Win32 CreateProcess with stdout pipe for progress. */
#include "analysis/OmniShotDetector.h"
#include "PathUtils.h"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace rt {

namespace {

std::string readAll(HANDLE h) {
    std::string out;
    char buf[4096];
    DWORD avail = 0;
    while (PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
        DWORD read = 0;
        if (ReadFile(h, buf, std::min(avail, (DWORD)sizeof(buf) - 1), &read, nullptr) && read > 0) {
            out.append(buf, read);
        } else break;
    }
    return out;
}

double getJsonNum(const std::string& j, const std::string& k) {
    auto p = j.find("\"" + k + "\": ");
    if (p == std::string::npos) return 0.0;
    p += k.size() + 4;
    auto e = j.find_first_of(",}\n", p);
    try { return std::stod(j.substr(p, e == std::string::npos ? j.size() : e - p)); }
    catch (...) { return 0.0; }
}

std::string getJsonStr(const std::string& j, const std::string& k) {
    auto p = j.find("\"" + k + "\": \"");
    if (p == std::string::npos) return {};
    p += k.size() + 5;
    auto e = j.find('"', p);
    return e == std::string::npos ? std::string{} : j.substr(p, e - p);
}

std::vector<DetectedCut> parseCuts(const std::string& j) {
    std::vector<DetectedCut> cuts;
    auto a = j.find("\"cuts\":");
    if (a == std::string::npos) return cuts;
    a = j.find('[', a);
    if (a == std::string::npos) return cuts;
    auto ae = j.find(']', a);
    if (ae == std::string::npos) return cuts;
    std::string arr = j.substr(a, ae - a + 1);
    size_t pos = 0;
    while ((pos = arr.find('{', pos)) != std::string::npos) {
        auto oe = arr.find('}', pos);
        if (oe == std::string::npos) break;
        std::string obj = arr.substr(pos, oe - pos + 1);
        DetectedCut c;
        c.frameNumber = static_cast<int64_t>(getJsonNum(obj, "frame"));
        c.timeSeconds = getJsonNum(obj, "time");
        c.score = static_cast<float>(getJsonNum(obj, "score"));
        cuts.push_back(c);
        pos = oe + 1;
    }
    return cuts;
}

int parseProgress(const std::string& line) {
    // "Progress: 42%"
    auto p = line.find("Progress: ");
    if (p == std::string::npos) return -1;
    p += 10;
    try { return std::stoi(line.substr(p, line.find('%', p) - p)); }
    catch (...) { return -1; }
}

struct Handle
{
    HANDLE value{nullptr};
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { close(); }
    void close() {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = nullptr;
    }
};

std::filesystem::path detectorDirectory()
{
    auto root = std::filesystem::path(L"tools/omnishotcut");
    std::error_code ec;
    if (std::filesystem::is_regular_file(root / L"detect.py", ec)) return root;
    if (const auto* appData = _wgetenv(L"LOCALAPPDATA"))
        return std::filesystem::path(appData) / L"ROUNDTABLE/tools/omnishotcut";
    return root;
}

struct DetectionFiles
{
    std::filesystem::path dir;
    DetectionFiles() {
        static std::atomic<uint64_t> serial{0};
        dir = std::filesystem::temp_directory_path() /
            ("rt-shot-" + std::to_string(GetCurrentProcessId()) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
             + "-" + std::to_string(serial++));
        if (!std::filesystem::create_directory(dir))
            throw std::runtime_error("Cannot create scene detection directory");
    }
    ~DetectionFiles() {
        std::error_code ec;
        std::filesystem::remove(dir / L"cuts.json", ec);
        std::filesystem::remove(dir / L"stderr.txt", ec);
        std::filesystem::remove(dir, ec);
    }
};

} // anon

OmniShotDetector::~OmniShotDetector() { cancel(); m_worker.stop(); }
void OmniShotDetector::cancel() { m_cancelled.store(true); }
bool OmniShotDetector::isAvailable() {
    std::error_code ec;
    return std::filesystem::is_regular_file(detectorDirectory() / L"detect.py", ec);
}

void OmniShotDetector::detectAsync(
    const std::filesystem::path& mp, int64_t sf, int64_t ef, float th,
    SceneDetectProgressFn onP, SceneDetectCompleteFn onC, SceneDetectErrorFn onE)
{
    cancel();
    m_worker.join();
    m_cancelled.store(false);
    m_running.store(true);
    m_worker.start("Shot detection",
        [this, mp, sf, ef, th, onP = std::move(onP), onC = std::move(onC),
         onE = std::move(onE)](std::stop_token) {
            std::vector<DetectedCut> cuts;
            std::string error;
            try {
                cuts = workerFunc(mp, sf, ef, th, onP);
            } catch (const std::exception& e) {
                error = e.what();
            }
            if (m_cancelled.load()) error = "Scene detection cancelled";
            m_running.store(false);
            if (!error.empty()) {
                if (onE) onE(std::move(error));
            } else if (onC) {
                onC(std::move(cuts));
            }
        });
}

std::vector<DetectedCut> OmniShotDetector::workerFunc(
    const std::filesystem::path& media, int64_t start, int64_t end, float,
    const SceneDetectProgressFn& onProgress)
{
    if (m_cancelled.load()) return {};
    if (start < 0 || end <= start) throw std::runtime_error("Invalid scene detection range");
    if (!std::filesystem::is_regular_file(media)) throw std::runtime_error("Cannot read video");
    const auto root = detectorDirectory();
    const auto script = root / L"detect.py";
    const auto checkpoint = root / L"checkpoints/OmniShotCut_ckpt.pth";
    if (!std::filesystem::is_regular_file(script) || !std::filesystem::is_regular_file(checkpoint))
        throw std::runtime_error("OmniShotCut tools or model are missing");

    DetectionFiles files;
    const auto output = files.dir / L"cuts.json";
    const auto errors = files.dir / L"stderr.txt";
    // All path arguments are files (never a directory with a trailing slash).
    // Do not pass through a shell, where percent signs expand or & splits commands.
    std::wstring command = L"python.exe -u \"" + script.wstring() + L"\" --input \"" + media.wstring()
        + L"\" --checkpoint \"" + checkpoint.wstring() + L"\" --output \"" + output.wstring()
        + L"\" --start-frame " + std::to_wstring(start) + L" --end-frame " + std::to_wstring(end);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle reader, writer;
    if (!CreatePipe(&reader.value, &writer.value, &sa, 0)
        || !SetHandleInformation(reader.value, HANDLE_FLAG_INHERIT, 0))
        throw std::runtime_error("Cannot create scene detection progress pipe");
    Handle err(CreateFileW(errors.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (err.value == INVALID_HANDLE_VALUE || input.value == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot open scene detection log");
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
                                                &limits, sizeof(limits)))
        throw std::runtime_error("Cannot create scene detection process group");

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = input.value;
    si.hStdOutput = writer.value;
    si.hStdError = err.value;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi))
        throw std::runtime_error("Failed to launch Python (err " + std::to_string(GetLastError()) + ")");
    Handle process(pi.hProcess), thread(pi.hThread);
    writer.close();
    err.close();
    // Assign before Python can launch ffmpeg.
    if (!AssignProcessToJobObject(job.value, process.value) || ResumeThread(thread.value) == DWORD(-1)) {
        TerminateProcess(process.value, 1);
        throw std::runtime_error("Cannot start the scene detection process group");
    }

    int lastPct = 0;
    std::string pending;
    while (!m_cancelled.load()) {
        const DWORD status = WaitForSingleObject(process.value, 100);
        if (status == WAIT_OBJECT_0) break;
        if (status != WAIT_TIMEOUT) throw std::runtime_error("Scene detection worker failed");
        pending += readAll(reader.value);
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            const int pct = parseProgress(pending.substr(0, pos));
            pending.erase(0, pos + 1);
            if (pct > lastPct && pct < 100) {
                lastPct = pct;
                if (onProgress) onProgress(pct / 100.0f, start + (end - start) * pct / 100, end);
            }
        }
        if (pending.size() > 8192) pending.clear();
    }
    job.close();
    if (m_cancelled.load()) {
        WaitForSingleObject(process.value, 1000);
        return {};
    }

    DWORD exitCode = 0;
    std::ifstream in(output);
    std::stringstream buffer;
    buffer << in.rdbuf();
    const auto json = buffer.str();
    if (const auto error = getJsonStr(json, "error"); !error.empty()) throw std::runtime_error(error);
    if (!GetExitCodeProcess(process.value, &exitCode) || exitCode != 0
        || json.find("\"cuts\":") == std::string::npos || json.find(']') == std::string::npos) {
        std::ifstream log(errors);
        std::string message(4096, '\0');
        log.read(message.data(), static_cast<std::streamsize>(message.size()));
        message.resize(static_cast<size_t>(log.gcount()));
        throw std::runtime_error("OmniShotCut failed (code " + std::to_string(exitCode) + ")\n" + message);
    }
    auto cuts = parseCuts(json);
    std::erase_if(cuts, [start, end](const auto& cut) {
        return cut.frameNumber <= start || cut.frameNumber >= end;
    });
    if (onProgress) onProgress(1.0f, end, end);
    return cuts;
}

} // namespace rt
