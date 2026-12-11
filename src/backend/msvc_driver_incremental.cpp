#include "backend/msvc_driver.hpp"
#include "common/encoding.hpp"

#include <iostream>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>
#include <cstdlib>
#include <cstdint>
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#endif

namespace vb6c3 {

namespace {

// opt3: FNV-1a 64位哈希 (跨运行稳定, 不依赖标准库实现)
std::string fnv1aHex(const void* data, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    std::ostringstream oss;
    oss << std::hex << h;
    return oss.str();
}

std::string hashString(const std::string& s) {
    return fnv1aHex(s.data(), s.size());
}

// 文件内容哈希; 读取失败返回空串
std::string hashFile(const std::string& path) {
    std::ifstream f = ifstreamUtf8(path, std::ios::binary);
    if (!f) return "";
    uint64_t h = 1469598103934665603ULL;
    char buf[65536];
    while (f.read(buf, sizeof(buf)) || f.gcount() > 0) {
        std::streamsize n = f.gcount();
        const unsigned char* p = reinterpret_cast<const unsigned char*>(buf);
        for (std::streamsize i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    }
    std::ostringstream oss;
    oss << std::hex << h;
    return oss.str();
}

// 解析 .c 及其递归包含的函数体片段中的本地 #include "xxx"，返回绝对路径列表。
// (opt3: 依赖跟踪 — 任一依赖文本变化即触发该 .c 重编译)
//
// ⚠ .inc 不是头文件: 它们是**函数体内** #include 的代码片段, 例如
// src/rtl/core/vb6forms/uc/detail/uc_hostmodel_setprop.inc 由 uc_hostmodel.c 在
// vb6_Host_SetProp 的函数体里包含。预处理器照样整段展开 ⇒ 内容变化必须进键。
// 只收 .h 时: 改了 .inc 而宿主 .c 没变 → 键不变 → --incremental 复用旧 obj →
// 链进旧函数体。这是 FIX-010 前三轮 CI 红、本机却全绿的真因 (CI 带 -Incremental)。
// 片段内/头文件内还可能再 include 别的片段/头, 故按出现顺序 BFS 展开, expanded 防环;
// incs 允许重复 (同一片段被包含两次), 与既有 .h 口径一致, 保持键的确定性。
// ⚠ .h 也必须**传递**展开: 生成代码通常只直接 include "vb6rtl.h", 而真正吃进键的
// 内联函数 (如 vb6_SaNdElemPtr) 在它 include 的 vb6rtl_array.h 里。只收直接 .h 时,
// 改了 vb6rtl_array.h 而生成代码文本没变 → 键不变 → --incremental 复用按旧头编的 obj
// → 内联体与 RTL .c 的新语义错配 (b209/b255 等一排 VBP 在 CI 上"输出不符", 本机
// 无缓存则全绿)。这与上面 .inc 那一档是同一个坑, 只是隔了一层头。
// srcDir: 生成代码目录; rtlDir: RTL 源码目录 (解包后 .c/.h/.inc 全部拍平在此)
std::vector<std::string> collectLocalIncludes(const std::string& cPath, const std::string& srcDir,
                                              const std::string& rtlDir) {
    std::vector<std::string> incs;
    std::vector<std::string> pending;             // 待展开的 .inc/.h (BFS)
    std::unordered_set<std::string> expanded;    // 已展开者, 防自包含/循环

    auto resolve = [&](const std::string& name) {
        std::string p = srcDir + "/" + name;
        if (!std::filesystem::exists(utf8ToPath(p)) && !rtlDir.empty()) {
            p = rtlDir + "/" + name;
        }
        return p;
    };

    auto scan = [&](const std::string& path) {
        std::ifstream f = ifstreamUtf8(path);
        if (!f) return;
        std::string line;
        while (std::getline(f, line)) {
            size_t hash = line.find('#');
            if (hash == std::string::npos) continue;
            size_t q1 = line.find('"', hash);
            if (q1 == std::string::npos) continue;
            size_t q2 = line.find('"', q1 + 1);
            if (q2 == std::string::npos) continue;
            std::string name = line.substr(q1 + 1, q2 - q1 - 1);
            if (name.size() < 3) continue;
            const bool isHeader = name.compare(name.size() - 2, 2, ".h") == 0;
            const bool isFragment = name.size() >= 4 &&
                                    name.compare(name.size() - 4, 4, ".inc") == 0;
            if (!isHeader && !isFragment) continue;
            std::string p = resolve(name);
            incs.push_back(p);
            if (expanded.insert(p).second) pending.push_back(p);
        }
    };

    scan(cPath);
    for (size_t i = 0; i < pending.size(); ++i) scan(pending[i]);
    return incs;
}

// 编译器自身身份 —— 把 --incremental 默认开之前的正确性背手。取本进程可执行文件 (C3.exe)
// 的**字节哈希**:
//   - 改了编译器源码 ⇒ 重链接 ⇒ 新哈希 ⇒ store 里所有键整体 miss ⇒ 必然用新编译器重编,
//     杜绝"改了编译器却复用旧 obj" (这是维护者要求"无缺陷才可默认开"的核心那一条)。
//   - 同一二进制跨 run / 跨工程 / 跨 console-GUI-DLL 恒定 ⇒ 不伤命中 (与 L149"路径类不进键"
//     不冲突 —— 这是内容身份, 不是每次都变的会话目录)。
//   - CI 各 job 下载同一份 C3.exe 产物 ⇒ 同一哈希 ⇒ 跨 job 的 objcache 复用不受影响。
// 测试可用 env C3_OBJCACHE_COMPILER_ID 注入不同值, 无需真重编即可验证背手是否接上。
std::string compilerId() {
    if (const char* e = std::getenv("C3_OBJCACHE_COMPILER_ID")) return std::string("env:") + e;
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(NULL, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= (DWORD)(sizeof(buf) / sizeof(buf[0]))) return std::string("unknown");
    std::string path;
    path.reserve(n);
    for (DWORD i = 0; i < n; ++i) path += (char)(buf[i] & 0xFF);
    std::string h = hashFile(path);
    return h.empty() ? std::string("unknown") : (std::string("exe:") + h);
}

// === ai/030 T30-A: 内容寻址的 obj store ===
// 与旧方案 (cacheDir + cache.txt 索引) 的三条分别：
//  1) RTL 那一族 .c 用**固定**的一套编译档编：与用户 -O/-g 无关，且 include 路径只给
//     rtlDir。⇒ RTL obj 只由 {架构, 工具串, RTL 源与其本地 include 的内容} 决定，一份
//     缓存服务所有工程/所有产物形态；工程里放一个同名 vb6rtl.h 也抢不动 (旧路径的 /I 与
//     依赖解析都**先查 srcDir**，见 ai/030 §四)。
//  2) obj 文件名里带键哈希 ⇒ 没有索引文件，也就没有"交替编两个项目互相抹记录"、
//     "cache.txt trunc 非原子重写"这两件事。键不对就是查不到，查不到就自己编 ——
//     **错配的 obj 不可能被"用错"，只可能被"没用上"**，这是随包带缓存 (T30-D) 敢做的条件。
//  3) store 落在 %LOCALAPPDATA%\C3\objcache ⇒ 跨输出目录、跨项目共享。
std::string objStoreDir(const std::string& fallback) {
#ifdef _WIN32
    wchar_t buf[1024];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf,
                                      static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n > 0 && n < sizeof(buf) / sizeof(buf[0])) {
        std::string base = pathToUtf8(std::filesystem::path(buf));
        if (!base.empty()) return base + "/C3/objcache";
    }
#endif
    return fallback;
}

// 工具串: cl.exe 全路径自带 VC 版本号 (.../MSVC/14.xx.yyyyy/bin/Hostx64/x64/cl.exe);
// 调用方环境里有 INCLUDE 时, 连 Windows SDK 的版本目录一起进 (dev shell 里跑 / 做完
// T30-C 每进程捕获一次 vcvars 环境之后, 这条总是成立)。
std::string toolsetTag(const std::string& clPath) {
    const char* inc = std::getenv("INCLUDE");
    return clPath + "|" + (inc ? inc : "");
}

// 一个 .c 真正生效的编译档。**路径类**选项一律不进键 —— 会话临时目录每次编译都换,
// 进了就永远不命中; 那些内容 (RTL 源/头) 本来就有独立哈希盖着。
std::string flagsKeyFor(bool isRtl, const MsvcDriverOptions& o) {
    std::string s = std::string(isRtl ? "rtl-fixed" : "user") + "|" + o.arch;
    if (isRtl) s += "|/Od";   // RTL 固定档: 用户的 -O 与 -g 都不改它
    else {
        s += "|/O" + std::to_string(o.optimizationLevel);
        if (o.debugInfo) s += "|/Zi";
    }
    if (o.arch == "x86") s += "|/MT";
    // C29-V6: 版本宏会改**声明面**(commctrl.h 在 _WIN32_IE>=0x0600 下给出 v6 的
    // TBBUTTONINFOW/类名宏) ⇒ 产物不同，必须进键，否则缓存会把 v5 声明下编出的 obj
    // 端给 v6 声明的编译 (ai/029 C29-5c 那条实测的正是这一族)。
    s += "|ver=" C3_V6_VERSION_DEFS;
    return s;
}

// 真正给 cl 的编译档 (与 flagsKeyFor 一一对应, 只差 /I 的路径)
std::string compileFlagsFor(bool isRtl, const MsvcDriverOptions& o,
                            const std::string& rtlDir, const std::string& srcDir) {
    std::ostringstream c;
    if (isRtl) {
        if (!rtlDir.empty()) c << " /I\"" << rtlDir << "\"";
        c << " /Od";
    } else {
        if (!rtlDir.empty()) c << " /I\"" << rtlDir << "\"";
        if (!srcDir.empty()) c << " /I\"" << srcDir << "\"";
        switch (o.optimizationLevel) {
            case 0: c << " /Od"; break;
            case 1: c << " /O1"; break;
            case 2: c << " /O2"; break;
            case 3: c << " /Ox"; break;
        }
        if (o.debugInfo) c << " /Zi /FS";
    }
    c << " /std:c11 /DUNICODE /D_UNICODE /utf-8 /D_CRT_SECURE_NO_WARNINGS"
         " /D_CRT_NONSTDC_NO_WARNINGS /W3";
    // C29-V6: 与 msvc_driver.cpp 那条非增量路同一套版本宏 —— 两边都得有，否则"增量编出来
    // 的产物"与"非增量编出来的"声明面不同。上面 flagsKeyFor 进键的就是这一串。
    c << C3_V6_VERSION_DEFS;
    // P10 恢复: RTL 源码直接编译, /Gy 函数级链接配合 /OPT:REF 剔除未引用 RTL 代码
    c << " /Gy";
    if (o.arch == "x86") c << (getenv("C3_DEBUG_CRT") ? " /MTd /D_DEBUG" : " /MT");
    return c.str();
}

// src 是否属于 RTL 那一族 (由 driver 从 exe 里解包出来的目录)
bool isRtlSource(const std::string& src, const std::string& rtlDir) {
    if (rtlDir.empty()) return false;
    if (src.compare(0, rtlDir.size(), rtlDir) != 0) return false;
    return src.size() > rtlDir.size() && (src[rtlDir.size()] == '/' || src[rtlDir.size()] == '\\');
}

// ai/030 §九 欠账①: store 淘汰 —— 只增不减会让 %LOCALAPPDATA%\C3\objcache 无限长大
// (工程每改一处就多一格 obj)。默认上限 2 GiB, env C3_OBJCACHE_CAP_MB 可覆盖 (测试压到 1MB 用);
// 超出后按 mtime 从旧到新删 store **根下**的 *.obj 与 *.pch (PCH blob, 方案 c 引入) 直到降回 80%。被并发构建正打开的文件
// 删除会失败 (共享冲突) —— 跳过即可, 下一轮再收。只删本函数认识的 .obj/.pch, 不碰 .tmp 与目录。.pch 被淘汰后
// 下轮 /Yc 重建 ⇒ 组 obj 因 genId 变而自动重编 (代次一致), 不会链错。
void pruneObjStore(const std::string& store) {
    long long capMB = 2048;
    if (const char* e = std::getenv("C3_OBJCACHE_CAP_MB")) {
        long long v = std::atoll(e);
        if (v > 0) capMB = v;
    }
    const unsigned long long cap = static_cast<unsigned long long>(capMB) * 1024ULL * 1024ULL;
    std::error_code ec;
    std::vector<std::pair<std::filesystem::file_time_type, std::pair<uintmax_t, std::string>>> files;
    unsigned long long total = 0;
    for (auto& de : std::filesystem::directory_iterator(utf8ToPath(store), ec)) {
        if (ec) return;
        std::error_code fec;
        if (!de.is_regular_file(fec)) continue;
        if (de.path().extension() != ".obj" && de.path().extension() != ".pch") continue;
        uintmax_t sz = de.file_size(fec);
        auto mt = de.last_write_time(fec);
        total += sz;
        files.push_back({mt, {sz, pathToUtf8(de.path())}});
    }
    if (total <= cap) return;
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    const unsigned long long target = cap * 4 / 5;
    for (auto& f : files) {
        if (total <= target) break;
        std::error_code rec;
        std::filesystem::remove(utf8ToPath(f.second.second), rec);
        if (!rec) total -= f.second.first;
    }
}

} // namespace

// opt3: 增量编译 — 基于内容哈希的 obj 级缓存。
// 每个 .c 的缓存记录 = 源文件哈希 + 依赖头文件哈希 + 编译选项指纹。
// 命中且缓存 obj 存在 → 跳过 cl 编译，直接复用 obj 链接。
bool MsvcDriver::compileAndLinkIncremental(const MsvcDriverOptions& options) {
    std::string cl = findClExe();
    std::string arch = options.arch;

    // obj 输出目录 (新编译的 obj 先落在这里, 链接成功后复制到缓存目录)
    std::string objDir = options.objDir;
    if (objDir.empty() && !options.outputFile.empty()) {
        std::filesystem::path outP(utf8ToPath(options.outputFile));
        objDir = pathToUtf8(outP.parent_path());
    }
    if (objDir.empty()) objDir = ".";
    std::string tmpLogPath = objDir + "/_c3_msvc_out.txt";

    // 缓存目录: 全局 store (%LOCALAPPDATA%\C3\objcache), 拿不到就退回 <outputDir>/.c3obj
    std::string cacheDir = options.incrementalCacheDir;
    if (cacheDir.empty()) cacheDir = objDir;
    std::string store = objStoreDir(cacheDir);
    std::error_code ec;
    std::filesystem::create_directories(utf8ToPath(store), ec);
    const std::string toolset = toolsetTag(cl);
    const std::string compId = compilerId();   // 编译器身份: 重编 C3.exe ⇒ 整 store 失效 (见 compilerId 注释)

    // PCH 并入增量路 (ai/030 第六十二刀, 方案 c)。关键事实: cl 的 /Yc 每次产**不同字节**的
    // .pch (连 /Brepro 也不确定) ⇒ 一个 /Yu 编出的 obj 只与"编译它时那一份 .pch"同代可链, 否则
    // LNK2011/坏二进制。故把 PCH 当作**按字节代次**缓存的 blob:
    //   - logicalKey = hash(档|flags|toolset|compId|prelude): 找缓存槽 (prelude 编进 exe ⇒ compId 盖住)。
    //   - 命中 (store 有 .pch+.obj): **拷回复用, 不重建** (满足"非变动不重建 pch"); genId=hashFile(.pch)。
    //   - 未命中/被淘汰: 写头+源 → /Yc 生成 → genId=hashFile(新 .pch) → 发布 .pch+.obj 到该 logicalKey。
    //   - 组内 TU 的 obj 键带 |pchgen:<genId> ⇒ 复用/重编永远与**实际 .pch 代次**配对, 淘汰后重建
    //     会得到新 genId ⇒ 组 obj 自动失效重编 (绝不链错代)。
    std::vector<std::string> reusedObjs;
    struct Pending { std::string src, objPath, storePath; };
    struct PchState {
        std::string hdr, gstem, preludeText, logicalKey;
        std::string hdrPath, pchSrcPath, pchPath, objPath;
        std::string pchStorePath, pchObjStorePath;
        std::string genId;
        std::vector<Pending> todo;
        size_t hits = 0;
    };
    std::vector<PchState> pchStates;
    std::unordered_map<std::string, size_t> srcToGroup;
    for (const auto& g : options.pchGroups) {
        if (g.sources.empty()) continue;
        PchState s;
        s.hdr = g.headerName;
        s.gstem = g.headerName;
        if (s.gstem.size() > 2 && s.gstem.compare(s.gstem.size() - 2, 2, ".h") == 0)
            s.gstem = s.gstem.substr(0, s.gstem.size() - 2);
        for (const auto& line : g.preludeLines) { s.preludeText += line; s.preludeText.push_back('\n'); }
        s.logicalKey = hashString(flagsKeyFor(false, options) + "|" + toolset + "|" + compId +
                                  "|pchbuild:" + s.hdr + ":" + hashString(s.preludeText));
        s.hdrPath = objDir + "/" + s.hdr;
        s.pchSrcPath = objDir + "/" + s.gstem + ".c";
        s.pchPath = objDir + "/" + s.gstem + ".pch";
        s.objPath = objDir + "/" + s.gstem + ".obj";
        s.pchStorePath = store + "/" + s.gstem + "_pcbb_" + s.logicalKey + ".pch";
        s.pchObjStorePath = store + "/" + s.gstem + "_pcbb_" + s.logicalKey + ".obj";
        size_t slot = pchStates.size();
        pchStates.push_back(s);
        for (const auto& srcInGrp : g.sources) srcToGroup[srcInGrp] = slot;
    }

    // 先把每组 PCH 解析出来 (恢复或建库) —— 必须在算 obj 键之前, 因为键要带 genId。
    std::string vcvarsPre = buildVcvarsPrefix(arch);
    std::string tmpIsoP = "set \"TMP=" + objDir + "\" && set \"TEMP=" + objDir + "\" && ";
    const std::string pidTag = std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
    auto storePut = [&](const std::string& from, const std::string& toPath) {
        std::error_code ec;
        if (std::filesystem::exists(utf8ToPath(toPath), ec)) return;   // 逻辑键内容一致, 已存在即同代
        std::string tmp = toPath + "." + pidTag + ".tmp";
        std::error_code cc;
        std::filesystem::copy_file(utf8ToPath(from), utf8ToPath(tmp),
                                   std::filesystem::copy_options::overwrite_existing, cc);
        if (cc) { std::filesystem::remove(utf8ToPath(tmp), std::error_code()); return; }
        std::filesystem::rename(utf8ToPath(tmp), utf8ToPath(toPath), cc);
        if (cc) std::filesystem::remove(utf8ToPath(tmp), std::error_code());
    };
    for (auto& ps : pchStates) {
        std::error_code ec;
        bool blobHit = std::filesystem::exists(utf8ToPath(ps.pchStorePath), ec)
                    && std::filesystem::exists(utf8ToPath(ps.pchObjStorePath), ec);
        if (blobHit) {
            std::error_code cc1, cc2;
            std::filesystem::copy_file(utf8ToPath(ps.pchStorePath), utf8ToPath(ps.pchPath),
                                       std::filesystem::copy_options::overwrite_existing, cc1);
            std::filesystem::copy_file(utf8ToPath(ps.pchObjStorePath), utf8ToPath(ps.objPath),
                                       std::filesystem::copy_options::overwrite_existing, cc2);
            if (cc1 || cc2) { std::cerr << "C3: PCH blob 恢复失败: " << ps.hdr << std::endl; return false; }
            ps.genId = hashFile(ps.pchPath);
            if (options.verbose) std::cout << "C3: [PCH-incr] 复用 .pch " << ps.hdr << " gen=" << ps.genId.substr(0, 8) << std::endl;
        } else {
            std::ofstream hf = ofstreamUtf8(ps.hdrPath, std::ios::out | std::ios::trunc);
            if (!hf) { std::cerr << "C3: 无法写 PCH 头: " << ps.hdrPath << std::endl; return false; }
            hf << "// Generated by vb6c3 (C3.exe) - PCH header (incremental)\n";
            hf << "// include block byte-identical to module prelude (src/backend/cgen_pch.hpp).\n";
            hf << ps.preludeText;
            hf.close();
            std::ofstream sf = ofstreamUtf8(ps.pchSrcPath, std::ios::out | std::ios::trunc);
            if (!sf) { std::cerr << "C3: 无法写 PCH 源: " << ps.pchSrcPath << std::endl; return false; }
            sf << "// Generated by vb6c3 (C3.exe) - PCH source\n";
            sf << "#include \"" << ps.hdr << "\"\n";
            sf.close();
            std::ostringstream pchCmd;
            pchCmd << cl << compileFlagsFor(false, options, options.rtlDir, options.srcDir)
                   << " /I\"" << objDir << "\" /c /Yc\"" << ps.hdr << "\" /Fp\"" << ps.pchPath
                   << "\" /Fo\"" << objDir << "/\" \"" << ps.pchSrcPath << "\"";
            std::string rspPch = objDir + "/_c3_cl_pch_" + ps.gstem + ".rsp";
            std::string pchLog = objDir + "/_c3_pch_" + ps.gstem + ".log";
            writeMsvcResponseFile(rspPch, pchCmd.str().substr(cl.length()));
            int pr = executeCommand(vcvarsPre + tmpIsoP + cl + " @\"" + rspPch + "\" > \"" + pchLog + "\" 2>&1");
            std::filesystem::remove(rspPch, std::error_code());
            if (pr != 0) { std::cerr << "C3: PCH 建库失败 (" << ps.hdr << ", exit " << pr << "); 见 " << pchLog << std::endl; return false; }
            ps.genId = hashFile(ps.pchPath);
            storePut(ps.pchPath, ps.pchStorePath);
            storePut(ps.objPath, ps.pchObjStorePath);
            if (options.verbose) std::cout << "C3: [PCH-incr] 建库 " << ps.hdr << " gen=" << ps.genId.substr(0, 8) << std::endl;
        }
    }

    std::vector<Pending> rtlTodo, userTodo;   // userTodo = 非组 (driver 自产 .c) 的 miss
    int rtlHits = 0, userHits = 0;            // userHits 含 PCH 组命中
    int fragDeps = 0;

    for (const auto& src : options.sourceFiles) {
        std::filesystem::path sp(utf8ToPath(src));
        std::string stem = pathToUtf8(sp.stem());
        bool isRtl = isRtlSource(src, options.rtlDir);
        size_t grp = static_cast<size_t>(-1);
        std::string pchTag;   // "" 或 "|pchgen:<genId>"
        if (!isRtl) {
            auto git2 = srcToGroup.find(src);
            if (git2 != srcToGroup.end()) pchTag = "|pchgen:" + pchStates[git2->second].genId;
        }
        if (!isRtl) { auto g = srcToGroup.find(src); if (g != srcToGroup.end()) grp = g->second; }
        // RTL 组的本地 include 只在 rtlDir 内解析: 工程里放同名头抢不动 (ai/030 §四)
        auto incs = collectLocalIncludes(src, isRtl ? std::string() : options.srcDir,
                                         options.rtlDir);
        std::string deps;
        for (auto& inc : incs) {
            deps += hashFile(inc);
            if (inc.size() >= 4 && inc.compare(inc.size() - 4, 4, ".inc") == 0) fragDeps++;
        }
        std::string srcHash = hashFile(src);
        std::string key = srcHash.empty()
            ? std::string()
            : hashString(flagsKeyFor(isRtl, options) + "|" + toolset + "|" + compId + pchTag + "|" + srcHash +
                         "|" + hashString(deps) + "|" + stem);
        std::string storePath = key.empty() ? std::string()
                                            : store + "/" + stem + "_" + key + ".obj";
        std::error_code kec;
        if (!storePath.empty() && std::filesystem::exists(utf8ToPath(storePath), kec)) {
            reusedObjs.push_back(storePath);
            if (isRtl) rtlHits++; else userHits++;   // 组命中也算 user
            continue;
        }
        std::string foDir = isRtl ? (objDir + "/rtl")
                          : (grp != static_cast<size_t>(-1) ? (objDir + "/g" + std::to_string(grp))
                                                            : (objDir + "/usr"));
        Pending p{src, foDir + "/" + stem + ".obj", storePath};
        if (isRtl)            rtlTodo.push_back(p);
        else if (grp != static_cast<size_t>(-1)) pchStates[grp].todo.push_back(p);
        else                  userTodo.push_back(p);
    }
    const int totalSrcs = static_cast<int>(options.sourceFiles.size());
    int userTodoTotal = static_cast<int>(userTodo.size());
    for (auto& ps : pchStates) userTodoTotal += static_cast<int>(ps.todo.size());
    const int hitCount = rtlHits + userHits;

    // ASCII 读数: 命中面走这条 (可被断言), 中文那条留给人看
    std::cerr << "C3: OBJCACHE rtl=" << rtlHits << "/" << (rtlHits + static_cast<int>(rtlTodo.size()))
              << " user=" << userHits << "/" << (userHits + userTodoTotal)
              << " total=" << hitCount << "/" << totalSrcs
              << " frag=" << fragDeps << std::endl;

    if (options.verbose) {
        std::cout << "C3: 增量编译: " << hitCount << "/" << totalSrcs
                  << " 个源文件命中缓存, 跳过编译 (store: " << store << ")" << std::endl;
    }

    // === 编译需要重编的 .c —— 按组各一次: 两组的编译档不同, 不能共用一条 cl 命令 ===
    auto runBatch = [&](const std::vector<Pending>& todo, const std::string& foDir,
                        bool isRtl, const std::string& rspTag,
                        const std::string& extra, bool useMP) -> bool {
        if (todo.empty()) return true;
        std::ostringstream compileCmd;
        compileCmd << cl << compileFlagsFor(isRtl, options, options.rtlDir, options.srcDir);
        if (!extra.empty()) compileCmd << " " << extra;
        if (useMP) compileCmd << " /MP";
        compileCmd << " /c /Fo\"" << foDir << "/\"";
        for (const auto& t : todo) compileCmd << " \"" << t.src << "\"";
        std::error_code mkec;
        std::filesystem::create_directories(utf8ToPath(foDir), mkec);
        std::string rspPath = objDir + "/_c3_cl_" + rspTag + ".rsp";
        // Fix 196: UTF-16LE+BOM (cl/link 按系统 ANSI 代码页读 @rsp, 见 msvc_driver.hpp)
        writeMsvcResponseFile(rspPath, compileCmd.str().substr(cl.length()));
        std::string vcvarsPrefix = buildVcvarsPrefix(arch);
        // Fix <vbeclipse> D8050: 同 msvc_driver.cpp —— 每次 cl 走独立 TMP/TEMP
        // (objDir = 本次 session 目录), 断掉同 runner 并行 GUI worker 的
        // c1.exe 在共享 %TEMP% 上互踩 _CL_*.tmp 那条路。
        std::string tmpIso1 = "set \"TMP=" + objDir + "\" && set \"TEMP=" + objDir + "\" && ";
        std::string fullCmd = vcvarsPrefix + tmpIso1 + cl + " @\"" + rspPath + "\" > \"" + tmpLogPath + "\" 2>&1";
        int ret = executeCommand(fullCmd);
        std::filesystem::remove(rspPath, std::error_code());
        if (ret != 0) {
            std::string outputDirForLog;
            if (!options.outputFile.empty()) {
                std::filesystem::path outP(utf8ToPath(options.outputFile));
                outputDirForLog = pathToUtf8(outP.parent_path());
            }
            if (outputDirForLog.empty()) outputDirForLog = ".";
            std::string errorLogPath = outputDirForLog + "/c3-error.log";
            std::ifstream tmpLog = ifstreamUtf8(tmpLogPath);
            std::ofstream errLog = ofstreamUtf8(errorLogPath, std::ios::out | std::ios::trunc);
            if (tmpLog && errLog) {
                errLog << "C3: Compilation failed (exit code " << ret << ")" << std::endl;
                // 失败留档完整命令与响应文件 (同 msvc_driver.cpp; rsp 为 UTF-16,
                // 这里写内存里的同一份 UTF-8 内容, 不回读文件)。rspPath 在本分支
                // 之前已删 (增量路径的成功清理), 段头里的路径仅作定位参考。
                errLog << "=== Command ===" << std::endl;
                errLog << fullCmd << std::endl;
                errLog << "=== Response File (" << rspPath << ") ===" << std::endl;
                errLog << compileCmd.str().substr(cl.length()) << std::endl;
                errLog << "=== MSVC Output ===" << std::endl;
                std::string line;
                while (std::getline(tmpLog, line)) errLog << line << "\n";
            }
            if (tmpLog) {
                tmpLog.clear();
                tmpLog.seekg(0);
                std::string line;
                while (std::getline(tmpLog, line)) std::cerr << line << std::endl;
            }
            std::cerr << "C3: 编译失败 (exit code " << ret << ")" << std::endl;
            std::cerr << "C3: 错误日志已保存: " << errorLogPath << std::endl;
            std::filesystem::remove(tmpLogPath, std::error_code());
            return false;
        }
        // 原子进 store: 同目录先拷临时名再改名 (同一分区, 不跨卷)。
        // 键就是内容哈希 ⇒ 并发放同一格是写同样字节, 谁先到位都算对 (ai/030 §六 T30-A)。
        const std::string pidTag = std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
        for (const auto& t : todo) {
            if (t.storePath.empty()) continue;
            std::error_code iec;
            if (!std::filesystem::exists(utf8ToPath(t.objPath), iec)) continue;
            if (std::filesystem::exists(utf8ToPath(t.storePath), iec)) continue;
            std::string tmp = t.storePath + "." + pidTag + ".tmp";
            std::error_code cec;
            std::filesystem::copy_file(utf8ToPath(t.objPath), utf8ToPath(tmp),
                                       std::filesystem::copy_options::overwrite_existing, cec);
            if (cec) continue;
            std::filesystem::rename(utf8ToPath(tmp), utf8ToPath(t.storePath), cec);
            if (cec) std::filesystem::remove(utf8ToPath(tmp), std::error_code());
        }
        return true;
    };

    std::vector<std::string> newObjs;      // 本批新编出来的 obj (链接输入)
    std::vector<std::string> pchObjPaths;  // 每组 PCH .obj (恢复或新建), 链接必需 (防 LNK2011)
    bool built = runBatch(rtlTodo, objDir + "/rtl", true, "rtl", "", true);
    if (built) built = runBatch(userTodo, objDir + "/usr", false, "user", "", true);
    for (const auto& t : rtlTodo)  newObjs.push_back(t.objPath);
    for (const auto& t : userTodo) newObjs.push_back(t.objPath);
    if (built) {
        for (size_t si = 0; si < pchStates.size(); ++si) {
            PchState& ps = pchStates[si];
            pchObjPaths.push_back(ps.objPath);   // 同代 PCH .obj 进链接
            if (!ps.todo.empty()) {              // 组内有 miss: /FI+/Yu 复用本组 .pch (与 genId 同代)
                std::string pchFlags = "/FI\"" + ps.hdr + "\" /Yu\"" + ps.hdr + "\" /Fp\"" + ps.pchPath +
                                       "\" /I\"" + objDir + "\"";
                bool okg = runBatch(ps.todo, objDir + "/g" + std::to_string(si), false,
                                    "grp" + std::to_string(si), pchFlags, false);
                for (const auto& t : ps.todo) newObjs.push_back(t.objPath);
                if (!okg) built = false;
            }
        }
    }
    std::filesystem::remove(tmpLogPath, std::error_code());
    if (!built) return false;

    // === 链接 (所有 obj: 复用的 + 新编译的) ===
    // 注意: 拆分为两步后编译阶段无源文件, cl /link 不会进入链接模式(D8003),
    // 因此链接阶段直接调用 link.exe (vcvarsall 后位于 PATH)。
    std::string linkExe = "link.exe";
    std::ostringstream linkCmd;
    linkCmd << linkExe << " /NOLOGO";
    if (options.isDll) {
        linkCmd << " /DLL";
    } else if (options.isGui) {
        // Fix 165: 与 msvc_driver.cpp 同步 — /ENTRY 取决于实际生成的入口函数
        linkCmd << " /SUBSYSTEM:WINDOWS";
        if (options.entryIsMain) linkCmd << " /ENTRY:mainCRTStartup";
    } else {
        linkCmd << " /SUBSYSTEM:CONSOLE";
    }
    if (!options.outputFile.empty()) linkCmd << " /OUT:\"" << options.outputFile << "\"";
    for (auto& o : reusedObjs) linkCmd << " \"" << o << "\"";
    for (auto& o : newObjs) linkCmd << " \"" << o << "\"";
    // PCH 组 .obj 必须进链接 (引用 /Yu 的 obj 不带同代 PCH .obj ⇒ LNK2011, 见 msvc_driver.cpp §56.53)
    for (auto& o : pchObjPaths) linkCmd << " \"" << o << "\"";
    // ai/vb-asm-extension-spec: ml64 汇编产物 (.obj) 也是链接输入
    appendExtraObjects(linkCmd, options);
    if (options.isDll) {
        if (!options.typelibResFile.empty()) linkCmd << " \"" << options.typelibResFile << "\"";
        if (!options.versionInfoResFile.empty()) linkCmd << " \"" << options.versionInfoResFile << "\"";
        if (!options.userResFile.empty()) linkCmd << " \"" << options.userResFile << "\"";
        if (!options.defFile.empty()) linkCmd << " /DEF:\"" << options.defFile << "\"";
        linkCmd << " ole32.lib oleaut32.lib uuid.lib advapi32.lib user32.lib shell32.lib gdi32.lib version.lib";
    } else if (options.isGui) {
        if (!options.typelibResFile.empty()) linkCmd << " \"" << options.typelibResFile << "\"";
        if (!options.versionInfoResFile.empty()) linkCmd << " \"" << options.versionInfoResFile << "\"";
        if (!options.manifestResFile.empty()) linkCmd << " \"" << options.manifestResFile << "\"";
        if (!options.userResFile.empty()) linkCmd << " \"" << options.userResFile << "\"";
        linkCmd << " user32.lib gdi32.lib shell32.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib comctl32.lib version.lib";
    } else {
        if (!options.typelibResFile.empty()) linkCmd << " \"" << options.typelibResFile << "\"";
        if (!options.versionInfoResFile.empty()) linkCmd << " \"" << options.versionInfoResFile << "\"";
        if (!options.manifestResFile.empty()) linkCmd << " \"" << options.manifestResFile << "\"";
        if (!options.userResFile.empty()) linkCmd << " \"" << options.userResFile << "\"";
        linkCmd << " ole32.lib oleaut32.lib uuid.lib advapi32.lib user32.lib shell32.lib gdi32.lib version.lib";
    }
    // ai/024 T02: 用户静态库 (归档) 的搜索根与库文件本体 — 与 msvc_driver.cpp 的
    // cl /link 路径共用同一个追加函数, 保证增量/非增量两条路径的链接输入一致。
    appendUserLibInputs(linkCmd, options);
    if (options.arch == "x86") linkCmd << " /MACHINE:X86";
    // P24-09 把 x86 的 RTL 与用户码都按 /MT 编 (obj 里带 /DEFAULTLIB:LIBCMT)，而这条链接路
    // 是直接叫 link.exe —— 不做处理时 linker 自己按默认的 /MD 档去配 msvcrt.lib，于是
    // LNK4098 (msvcrt 与 libcmt 冲突) + LNK2019 找不到 __except_handler4_common (SEH4 是 x86
    // 独有，x64 不报)。默认路径经 cl /link 链接，cl 会替我们把这条配平 —— 所以只有增量路会翻，
    // 而 --incremental 在 ai/030 T30-B 之前从没进过任何回归，这个洞就一直没被踩过。见 030 §10.7。
    if (options.arch == "x86") linkCmd << " /NODEFAULTLIB:msvcrt.lib";
    // czUI fix (exe 体积): RTL 与用户码都按 /Gy 编成函数级 COMDAT, 但链接从没发
    // /OPT:REF —— 未被引用的大片 RTL (winsock/data/ole/uc/...) 全进了 exe,
    // Menu3D 13MB vs VB6 原生 2.5MB。/OPT:REF 剔除未引用 COMDAT, /OPT:ICF 折叠
    // 重复段。注意: 不可与增量链接共存, 本路径本就是一次性直调 link.exe, 无碍。
    linkCmd << " /OPT:REF /OPT:ICF";
    if (options.debugInfo) linkCmd << " /DEBUG /MAP";

    std::string linkRsp = objDir + "/_c3_link_args.rsp";
    // Fix 196: UTF-16LE+BOM (link.exe 直调 @rsp 同样按 ANSI 代码页读, 实测 UTF-8 → LNK1117)
    writeMsvcResponseFile(linkRsp, linkCmd.str().substr(linkExe.length()));
    std::string vcvarsPrefix2 = buildVcvarsPrefix(arch);
    // Fix <vbeclipse> D8050: 链接同样按 session objDir 隔离 TMP/TEMP, 与 cl 一致。
    std::string tmpIso2 = "set \"TMP=" + objDir + "\" && set \"TEMP=" + objDir + "\" && ";
    std::string fullLinkCmd = vcvarsPrefix2 + tmpIso2 + linkExe + " @\"" + linkRsp + "\" > \"" + tmpLogPath + "\" 2>&1";

    if (options.verbose) {
        std::cout << "C3: 执行: " << fullLinkCmd << std::endl;
    }

    int ret2 = executeCommand(fullLinkCmd);
    if (ret2 != 0) {
        std::string outputDirForLog;
        if (!options.outputFile.empty()) {
            std::filesystem::path outP(utf8ToPath(options.outputFile));
            outputDirForLog = pathToUtf8(outP.parent_path());
        }
        if (outputDirForLog.empty()) outputDirForLog = ".";
        std::string errorLogPath = outputDirForLog + "/c3-error.log";
        std::ifstream tmpLog = ifstreamUtf8(tmpLogPath);
        std::ofstream errLog = ofstreamUtf8(errorLogPath, std::ios::out | std::ios::trunc);
        if (tmpLog && errLog) {
            errLog << "C3: Compilation failed (exit code " << ret2 << ")" << std::endl;
            // 失败留档完整命令与响应文件 (同 msvc_driver.cpp 编译分支)。
            errLog << "=== Command ===" << std::endl;
            errLog << fullLinkCmd << std::endl;
            errLog << "=== Response File (" << linkRsp << ") ===" << std::endl;
            errLog << linkCmd.str().substr(linkExe.length()) << std::endl;
            errLog << "=== MSVC Output ===" << std::endl;
            std::string line;
            while (std::getline(tmpLog, line)) errLog << line << "\n";
        }
        if (tmpLog) {
            tmpLog.clear();
            tmpLog.seekg(0);
            std::string line;
            while (std::getline(tmpLog, line)) std::cerr << line << std::endl;
        }
        std::cerr << "C3: 编译失败 (exit code " << ret2 << ")" << std::endl;
        std::cerr << "C3: 错误日志已保存: " << errorLogPath << std::endl;
        std::filesystem::remove(tmpLogPath, std::error_code());
        std::filesystem::remove(linkRsp, std::error_code());
        return false;
    }
    std::filesystem::remove(tmpLogPath, std::error_code());
    std::filesystem::remove(linkRsp, std::error_code());

    if (options.verbose) {
        std::cout << "C3: 编译成功: " << options.outputFile << std::endl;
    }
    // ai/030 §九 欠账①: 链接成功后才收店 —— 本轮的链接输入已消费完, 删旧格子不会
    // 打断任何在飞的链接 (别的进程正读的文件删不掉, 会自然跳过)。
    pruneObjStore(store);
    return true;
}

} // namespace vb6c3
