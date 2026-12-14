#include <jni.h>
#include <fcntl.h>
#include <sys/statfs.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "zarchive/zarchivewriter.h"

#ifndef O_LARGEFILE
#define O_LARGEFILE 0
#endif

namespace fs = std::filesystem;

static std::atomic<bool> g_cancelRequested{false};

struct DetectedTitle {
    fs::path rootDir;
    std::string titleId;
    std::string titleVersion;
    std::string wuaFolderName;
    std::string typeLabel;
};

static std::string describeErrno(int err) {
    if (err == EFBIG) {
        return "File too large for storage format (FAT32 SD cards have a 4 GB max file limit — format as exFAT on PC or use Alternative output path)";
    }
    if (err == ENOSPC) {
        return "Not enough free storage space";
    }
    if (err == EACCES || err == EPERM || err == EROFS) {
        return std::string("Permission denied or read-only storage (") + std::strerror(err) + ")";
    }
    if (err != 0) {
        return std::string(std::strerror(err)) + " (errno " + std::to_string(err) + ")";
    }
    return "Unknown I/O write error";
}

static std::string trimStr(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) start++;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) end--;
    return s.substr(start, end - start);
}

static std::string extractXmlTag(const std::string& xml, const std::string& tag) {
    std::string openPrefix = "<" + tag;
    size_t openPos = xml.find(openPrefix);
    if (openPos == std::string::npos) return "";
    size_t gtPos = xml.find('>', openPos + openPrefix.size());
    if (gtPos == std::string::npos) return "";
    std::string closeTag = "</" + tag + ">";
    size_t closePos = xml.find(closeTag, gtPos + 1);
    if (closePos == std::string::npos) return "";
    return trimStr(xml.substr(gtPos + 1, closePos - (gtPos + 1)));
}

static bool parseMetaXml(const fs::path& metaXmlPath, DetectedTitle& outTitle) {
    std::ifstream in(metaXmlPath, std::ios::binary);
    if (!in.is_open()) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string xml = ss.str();

    std::string rawId = extractXmlTag(xml, "title_id");
    std::string rawVer = extractXmlTag(xml, "title_version");
    if (rawId.size() != 16) return false;

    std::string lowerId = rawId;
    std::transform(lowerId.begin(), lowerId.end(), lowerId.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    std::string versionStr = "0";
    if (!rawVer.empty()) {
        try {
            unsigned long long v = std::stoull(rawVer);
            versionStr = std::to_string(v);
        } catch (...) {
            versionStr = "0";
        }
    }

    outTitle.rootDir = metaXmlPath.parent_path().parent_path();
    outTitle.titleId = lowerId;
    outTitle.titleVersion = versionStr;
    outTitle.wuaFolderName = lowerId + "_v" + versionStr;

    if (lowerId.rfind("00050000", 0) == 0) {
        outTitle.typeLabel = "Base Game";
    } else if (lowerId.rfind("0005000e", 0) == 0) {
        outTitle.typeLabel = "Update";
    } else if (lowerId.rfind("0005000c", 0) == 0) {
        outTitle.typeLabel = "DLC";
    } else {
        outTitle.typeLabel = "Title";
    }
    return true;
}

struct WriterContext {
    std::vector<char> outBuf;
    size_t bufUsed = 0;
    int fd = -1;
    std::string outPath;
    std::string errorMsg;
    bool error = false;

    WriterContext() : outBuf(8 * 1024 * 1024) {}

    ~WriterContext() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    bool writeRaw(const char* ptr, size_t len) {
        size_t written = 0;
        while (written < len) {
            errno = 0;
            ssize_t res = ::write(fd, ptr + written, len - written);
            if (res < 0) {
                if (errno == EINTR) continue;
                int err = errno;
                error = true;
                errorMsg = "Write failed: " + describeErrno(err);
                return false;
            }
            written += static_cast<size_t>(res);
        }
        return true;
    }

    bool flushBuffer() {
        if (fd < 0 || error) return false;
        if (bufUsed > 0) {
            if (!writeRaw(outBuf.data(), bufUsed)) {
                return false;
            }
            bufUsed = 0;
        }
        return true;
    }

    void closeFile(bool checkError) {
        if (fd < 0) return;
        if (checkError && !error) {
            flushBuffer();
        }
        errno = 0;
        int res = ::close(fd);
        fd = -1;
        if (checkError && !error && res != 0) {
            int err = errno;
            error = true;
            errorMsg = "Close/sync failed: " + describeErrno(err);
        }
    }
};

static void cbNewOutputFile(const int32_t /* partIndex */, void* ctx) {
    auto* wctx = static_cast<WriterContext*>(ctx);
    if (wctx->fd < 0 && !wctx->error) {
        errno = 0;
        wctx->fd = ::open(wctx->outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_LARGEFILE, 0666);
        if (wctx->fd < 0) {
            int err = errno;
            wctx->error = true;
            wctx->errorMsg = "Could not create file: " + describeErrno(err);
        }
    }
}

static void cbWriteOutputData(const void* data, size_t length, void* ctx) {
    auto* wctx = static_cast<WriterContext*>(ctx);
    if (wctx->error || length == 0) return;
    if (wctx->fd < 0) {
        wctx->error = true;
        wctx->errorMsg = "Output file was never opened for writing";
        return;
    }

    const char* src = static_cast<const char*>(data);
    if (length >= wctx->outBuf.size()) {
        if (!wctx->flushBuffer()) return;
        wctx->writeRaw(src, length);
        return;
    }

    if (wctx->bufUsed + length > wctx->outBuf.size()) {
        if (!wctx->flushBuffer()) return;
    }
    std::memcpy(wctx->outBuf.data() + wctx->bufUsed, src, length);
    wctx->bufUsed += length;
}

static std::string formatSize(uint64_t bytes) {
    char buf[64];
    double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 1.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", gb);
    } else {
        double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        std::snprintf(buf, sizeof(buf), "%.0f MB", mb);
    }
    return std::string(buf);
}

static std::string formatEta(double seconds) {
    if (seconds < 0 || seconds > 86400) return "calculating...";
    int totalSec = static_cast<int>(seconds);
    int mins = totalSec / 60;
    int secs = totalSec % 60;
    char buf[64];
    if (mins > 0) {
        std::snprintf(buf, sizeof(buf), "~%dm %ds left", mins, secs);
    } else {
        std::snprintf(buf, sizeof(buf), "~%ds left", secs);
    }
    return std::string(buf);
}

static void sendLog(JNIEnv* env, jobject thiz, jmethodID logMethod, const std::string& text) {
    if (logMethod != nullptr) {
        jstring jText = env->NewStringUTF(text.c_str());
        env->CallVoidMethod(thiz, logMethod, jText);
        env->DeleteLocalRef(jText);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_wuapacker_app_MainActivity_cancelPacking(JNIEnv* /* env */, jobject /* this */) {
    g_cancelRequested.store(true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_wuapacker_app_MainActivity_packFolderToWua(
        JNIEnv* env, jobject thiz, jstring jInputDir, jstring jOutputFile) {
    g_cancelRequested.store(false);

    const char* inputDirCStr = env->GetStringUTFChars(jInputDir, nullptr);
    const char* outputFileCStr = env->GetStringUTFChars(jOutputFile, nullptr);

    std::string inputDir(inputDirCStr);
    std::string outputFile(outputFileCStr);
    env->ReleaseStringUTFChars(jInputDir, inputDirCStr);
    env->ReleaseStringUTFChars(jOutputFile, outputFileCStr);

    if (!fs::exists(inputDir) || !fs::is_directory(inputDir)) {
        return env->NewStringUTF(("Error: Input folder does not exist:\n" + inputDir).c_str());
    }

    std::string normIn = fs::path(inputDir).lexically_normal().generic_string();
    std::string normOut = fs::path(outputFile).lexically_normal().generic_string();
    if (normOut.rfind(normIn + "/", 0) == 0) {
        return env->NewStringUTF("Error: Output folder cannot be inside the input game folder.");
    }

    jclass cls = env->GetObjectClass(thiz);
    jmethodID progressMethod = env->GetMethodID(cls, "updateProgress", "(ILjava/lang/String;)V");
    jmethodID logMethod = env->GetMethodID(cls, "updateLog", "(Ljava/lang/String;)V");

    // 1. Auto-detect all Wii U titles (Base Game, Update, DLC) via meta/meta.xml
    std::vector<DetectedTitle> titles;
    std::set<std::string> seenWuaFolders;
    auto lastLogUpdate = std::chrono::steady_clock::now();

    try {
        for (const auto& entry : fs::recursive_directory_iterator(
                 inputDir, fs::directory_options::skip_permission_denied)) {
            if (g_cancelRequested.load()) {
                return env->NewStringUTF("Cancelled.");
            }
            if (entry.is_regular_file()) {
                fs::path p = entry.path();
                if (p.filename() == "meta.xml" && p.parent_path().filename() == "meta") {
                    DetectedTitle title;
                    if (parseMetaXml(p, title)) {
                        if (seenWuaFolders.insert(title.wuaFolderName).second) {
                            titles.push_back(title);
                            sendLog(env, thiz, logMethod,
                                    "Detected " + title.typeLabel + " (" + title.wuaFolderName + ")");
                        }
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        return env->NewStringUTF((std::string("Scan error: ") + e.what()).c_str());
    }

    if (titles.empty()) {
        return env->NewStringUTF(
            "Error: No Wii U game, update, or DLC folders found (missing meta/meta.xml).\n"
            "Select a game folder containing your Base Game, Update, and DLC subfolders.");
    }

    // 2. Calculate total bytes across all detected titles
    uint64_t totalBytes = 0;
    try {
        for (const auto& title : titles) {
            for (const auto& entry : fs::recursive_directory_iterator(
                     title.rootDir, fs::directory_options::skip_permission_denied)) {
                if (g_cancelRequested.load()) {
                    return env->NewStringUTF("Cancelled.");
                }
                if (entry.is_regular_file()) {
                    std::error_code ec;
                    uint64_t sz = entry.file_size(ec);
                    if (!ec) totalBytes += sz;
                    auto now = std::chrono::steady_clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastLogUpdate).count() >= 150) {
                        lastLogUpdate = now;
                        std::string relPath = fs::relative(entry.path(), title.rootDir).generic_string();
                        sendLog(env, thiz, logMethod, "Scanning [" + title.typeLabel + "]: " + relPath);
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        return env->NewStringUTF((std::string("Scan error: ") + e.what()).c_str());
    }

    if (totalBytes == 0) {
        return env->NewStringUTF("Error: Detected Wii U folders contain no files.");
    }

    // 3. Pre-flight check for FAT32 4 GB limit & free space
    std::string outParent = fs::path(outputFile).parent_path().string();
    struct statfs st{};
    if (!outParent.empty() && statfs(outParent.c_str(), &st) == 0) {
        uint64_t availBytes = static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_bsize);
        if (st.f_type == 0x4d44 && totalBytes > (4ULL * 1024 * 1024 * 1024)) {
            return env->NewStringUTF(
                "Error: Output drive is formatted as FAT32 (4 GB max file size).\n"
                "Format your SD card as exFAT on a PC, or enable 'Alternative output path' to save to internal storage.");
        }
        if (availBytes < (totalBytes / 2) && availBytes < (512ULL * 1024 * 1024)) {
            std::string spaceErr = "Error: Very low free space on output drive (" +
                                   formatSize(availBytes) + " free). Free up space or pick another folder.";
            return env->NewStringUTF(spaceErr.c_str());
        }
    }

    // 4. Pack each detected title into <title_id>_v<version>/ inside the .wua
    WriterContext ctx;
    ctx.outPath = outputFile;
    bool cancelled = false;

    try {
        ZArchiveWriter writer(cbNewOutputFile, cbWriteOutputData, &ctx);
        if (ctx.error) {
            return env->NewStringUTF(("Error: " + ctx.errorMsg + "\nTarget: " + outputFile).c_str());
        }

        std::vector<char> buffer(8 * 1024 * 1024);
        uint64_t processedBytes = 0;
        auto startTime = std::chrono::steady_clock::now();
        auto lastUpdate = startTime;
        lastLogUpdate = startTime;

        for (const auto& title : titles) {
            if (cancelled || ctx.error) break;

            writer.MakeDir(title.wuaFolderName.c_str(), false);

            for (const auto& entry : fs::recursive_directory_iterator(
                     title.rootDir, fs::directory_options::skip_permission_denied)) {
                if (g_cancelRequested.load()) {
                    cancelled = true;
                    break;
                }
                if (ctx.error) break;

                std::string relPath = fs::relative(entry.path(), title.rootDir).generic_string();
                std::string archivePath = title.wuaFolderName + "/" + relPath;

                if (entry.is_directory()) {
                    writer.MakeDir(archivePath.c_str(), false);
                } else if (entry.is_regular_file()) {
                    auto nowLog = std::chrono::steady_clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(nowLog - lastLogUpdate).count() >= 150) {
                        lastLogUpdate = nowLog;
                        sendLog(env, thiz, logMethod, "Packing [" + title.typeLabel + "]: " + relPath);
                    }

                    if (!writer.StartNewFile(archivePath.c_str())) {
                        ctx.error = true;
                        ctx.errorMsg = "Failed to add file " + archivePath;
                        break;
                    }

                    std::ifstream inFile(entry.path(), std::ios::binary);
                    if (!inFile.is_open()) {
                        ctx.error = true;
                        ctx.errorMsg = "Could not read input file: " + relPath;
                        break;
                    }

                    while (inFile) {
                        if (g_cancelRequested.load()) {
                            cancelled = true;
                            break;
                        }
                        if (ctx.error) break;

                        inFile.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                        std::streamsize bytesRead = inFile.gcount();
                        if (bytesRead > 0) {
                            writer.AppendData(buffer.data(), static_cast<size_t>(bytesRead));
                            if (ctx.error) break;
                            processedBytes += static_cast<uint64_t>(bytesRead);

                            auto now = std::chrono::steady_clock::now();
                            auto elapsedSinceUpdate = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastUpdate).count();
                            if (elapsedSinceUpdate >= 500 && progressMethod != nullptr && totalBytes > 0) {
                                lastUpdate = now;
                                int pct = static_cast<int>((processedBytes * 100) / totalBytes);
                                if (pct > 99) pct = 99;

                                double totalElapsedSec = std::chrono::duration<double>(now - startTime).count();
                                double etaSec = -1.0;
                                if (totalElapsedSec > 1.0 && processedBytes > 0) {
                                    double bytesPerSec = static_cast<double>(processedBytes) / totalElapsedSec;
                                    etaSec = static_cast<double>(totalBytes - processedBytes) / bytesPerSec;
                                }

                                std::string msg = std::to_string(pct) + "%  •  " +
                                                  formatSize(processedBytes) + " / " + formatSize(totalBytes) +
                                                  "  •  " + formatEta(etaSec);
                                jstring jMsg = env->NewStringUTF(msg.c_str());
                                env->CallVoidMethod(thiz, progressMethod, pct, jMsg);
                                env->DeleteLocalRef(jMsg);
                            }
                        }
                    }
                    if (cancelled || ctx.error) break;
                }
            }
        }

        if (cancelled) {
            sendLog(env, thiz, logMethod, "Closing and removing incomplete .wua file...");
            ctx.closeFile(false);
        } else if (ctx.error) {
            sendLog(env, thiz, logMethod, "Write error detected, cleaning up...");
            ctx.closeFile(false);
        } else {
            if (progressMethod != nullptr) {
                jstring jMsg = env->NewStringUTF("Finalizing .wua archive...");
                env->CallVoidMethod(thiz, progressMethod, 99, jMsg);
                env->DeleteLocalRef(jMsg);
            }
            sendLog(env, thiz, logMethod, "Finalizing: Writing file tree, offset table & SHA-256 footer...");
            writer.Finalize();

            if (!ctx.error) {
                sendLog(env, thiz, logMethod, "Syncing to storage (may take a moment on SD cards)...");
                ctx.closeFile(true);
            } else {
                ctx.closeFile(false);
            }
        }
    } catch (const std::exception& e) {
        ctx.error = true;
        ctx.errorMsg = std::string("Exception: ") + e.what();
        ctx.closeFile(false);
    }

    if (cancelled) {
        std::error_code ec;
        fs::remove(outputFile, ec);
        return env->NewStringUTF("Cancelled. Incomplete .wua file removed.");
    }

    if (ctx.error) {
        std::error_code ec;
        fs::remove(outputFile, ec);
        return env->NewStringUTF(("Error: " + ctx.errorMsg + "\nTarget: " + outputFile).c_str());
    }

    std::error_code ec;
    if (!fs::exists(outputFile, ec) || ec) {
        return env->NewStringUTF(("Error: Output file was not found after writing:\n" + outputFile).c_str());
    }
    uint64_t finalSize = fs::file_size(outputFile, ec);
    if (ec || finalSize == 0) {
        return env->NewStringUTF(("Error: Output file is empty (0 bytes):\n" + outputFile).c_str());
    }

    std::string summary;
    for (size_t i = 0; i < titles.size(); ++i) {
        if (i > 0) summary += ", ";
        summary += titles[i].typeLabel;
    }

    std::string successMsg = "Success! Packed [" + summary + "] (" + formatSize(finalSize) + ") to:\n" + outputFile;
    return env->NewStringUTF(successMsg.c_str());
}