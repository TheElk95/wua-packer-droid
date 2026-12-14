#include <jni.h>
#include <sys/statfs.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "zarchive/zarchivewriter.h"

namespace fs = std::filesystem;

static std::atomic<bool> g_cancelRequested{false};

struct WriterContext {
    std::vector<char> outBuf;
    std::ofstream outFile;
    std::string outPath;
    std::string errorMsg;
    bool error = false;

    WriterContext() : outBuf(8 * 1024 * 1024) {}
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

static void cbNewOutputFile(const int32_t partIndex, void* ctx) {
    auto* wctx = static_cast<WriterContext*>(ctx);
    if (partIndex == 0) {
        errno = 0;
        wctx->outFile.rdbuf()->pubsetbuf(wctx->outBuf.data(), static_cast<std::streamsize>(wctx->outBuf.size()));
        wctx->outFile.open(wctx->outPath, std::ios::binary | std::ios::trunc);
        if (!wctx->outFile.is_open()) {
            int err = errno;
            wctx->error = true;
            wctx->errorMsg = "Could not create file: " + describeErrno(err);
        }
    }
}

static void cbWriteOutputData(const void* data, size_t length, void* ctx) {
    auto* wctx = static_cast<WriterContext*>(ctx);
    if (!wctx->error && wctx->outFile.is_open()) {
        errno = 0;
        wctx->outFile.write(static_cast<const char*>(data), static_cast<std::streamsize>(length));
        if (!wctx->outFile) {
            int err = errno;
            wctx->error = true;
            wctx->errorMsg = "Write failed: " + describeErrno(err);
        }
    }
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

    // Prevent infinite loop if output file is placed inside the input folder
    std::string normIn = fs::path(inputDir).lexically_normal().generic_string();
    std::string normOut = fs::path(outputFile).lexically_normal().generic_string();
    if (normOut.rfind(normIn + "/", 0) == 0) {
        return env->NewStringUTF("Error: Output folder cannot be inside the input game folder.");
    }

    jclass cls = env->GetObjectClass(thiz);
    jmethodID progressMethod = env->GetMethodID(cls, "updateProgress", "(ILjava/lang/String;)V");
    jmethodID logMethod = env->GetMethodID(cls, "updateLog", "(Ljava/lang/String;)V");

    uint64_t totalBytes = 0;
    auto lastLogUpdate = std::chrono::steady_clock::now();
    try {
        for (const auto& entry : fs::recursive_directory_iterator(
                 inputDir, fs::directory_options::skip_permission_denied)) {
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
                    std::string relPath = fs::relative(entry.path(), inputDir).generic_string();
                    sendLog(env, thiz, logMethod, "Scanning: " + relPath);
                }
            }
        }
    } catch (const std::exception& e) {
        return env->NewStringUTF((std::string("Scan error: ") + e.what()).c_str());
    }

    if (totalBytes == 0) {
        return env->NewStringUTF(("Error: No files found inside:\n" + inputDir).c_str());
    }

    // Pre-flight check: detect FAT32 4 GB limit and low free space on output drive
    std::string outParent = fs::path(outputFile).parent_path().string();
    struct statfs st{};
    if (!outParent.empty() && statfs(outParent.c_str(), &st) == 0) {
        uint64_t availBytes = static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_bsize);
        // 0x4d44 = MSDOS_SUPER_MAGIC (FAT32 / vfat)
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

        for (const auto& entry : fs::recursive_directory_iterator(
                 inputDir, fs::directory_options::skip_permission_denied)) {
            if (g_cancelRequested.load()) {
                cancelled = true;
                break;
            }
            if (ctx.error) {
                break;
            }

            std::string relPath = fs::relative(entry.path(), inputDir).generic_string();
            if (entry.is_directory()) {
                writer.MakeDir(relPath.c_str(), false);
            } else if (entry.is_regular_file()) {
                auto nowLog = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(nowLog - lastLogUpdate).count() >= 150) {
                    lastLogUpdate = nowLog;
                    sendLog(env, thiz, logMethod, "Packing: " + relPath);
                }

                if (!writer.StartNewFile(relPath.c_str())) {
                    ctx.error = true;
                    ctx.errorMsg = "Failed to add file " + relPath;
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
                    if (ctx.error) {
                        break;
                    }

                    inFile.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                    std::streamsize bytesRead = inFile.gcount();
                    if (bytesRead > 0) {
                        writer.AppendData(buffer.data(), static_cast<size_t>(bytesRead));
                        if (ctx.error) {
                            break;
                        }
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

        if (cancelled) {
            sendLog(env, thiz, logMethod, "Closing and removing incomplete .wua file...");
            ctx.outFile.close();
        } else if (ctx.error) {
            sendLog(env, thiz, logMethod, "Write error detected, cleaning up...");
            ctx.outFile.close();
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
                errno = 0;
                ctx.outFile.flush();
                if (!ctx.outFile) {
                    int err = errno;
                    ctx.error = true;
                    ctx.errorMsg = "Flush failed: " + describeErrno(err);
                }
            }

            errno = 0;
            ctx.outFile.close();
            if (!ctx.error && ctx.outFile.fail()) {
                int err = errno;
                ctx.error = true;
                ctx.errorMsg = "Close/sync failed: " + describeErrno(err);
            }
        }
    } catch (const std::exception& e) {
        ctx.error = true;
        ctx.errorMsg = std::string("Exception: ") + e.what();
        ctx.outFile.close();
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

    std::string successMsg = "Success! Saved (" + formatSize(finalSize) + ") to:\n" + outputFile;
    return env->NewStringUTF(successMsg.c_str());
}