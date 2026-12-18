package com.doro.terminal.shell.linux

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.util.Log
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest

/**
 * 桌面在线修复器（热更新）。
 *
 * 背景：自研 lite-desktop compositor 是桌面层问题（退出码 127、黑屏、Wayland、
 * 渲染）的根源，但它只是一个约 70KB 的 ARM64 ELF，放在 rootfs 的
 * /opt/lite-desktop/bin/。以前每修一个 bug 都要重打 1.65GB 整包让用户重下。
 *
 * 现在改为：二进制单独走 GitHub Release 发布，App 进入桌面前检查一个极小的
 * patch-manifest.json，版本更新就只下载这几十 KB 的二进制、校验 SHA256 后
 * 原子替换。以后修桌面问题，用户不再下载整包，一次几十 KB 的增量修复即可。
 *
 * 设计要点：
 * - 清单/binary 都走多镜像回退（直连 + gh-proxy），无网时静默跳过，绝不阻塞桌面。
 * - 严格校验：大小 + SHA256 + ELF magic，任一不符即放弃，且保留旧版本备份可回滚。
 * - host 侧 chmod 0755 + 容器内 root chmod 双保险，避免 Husk shim 下执行位丢失。
 */
object DesktopPatchManager {
    private const val TAG = "DesktopPatch"

    /** 这个 APK 内置的桌面版本。补丁清单版本大于它才需要更新。
     *  重新打整包并内置新二进制时，把这里和 manifest 版本对齐即可。 */
    private const val BUILTIN_VERSION = 5

    private const val PATCH_REPO = "Tryonbot/Linuxhub"
    private const val PATCH_TAG = "lite-desktop-patch"
    private const val MANIFEST_ASSET = "patch-manifest.json"
    private const val VERSION_MARKER = ".doro-lite-patch-version"
    private const val BIN_REL = "opt/lite-desktop/bin/lite-desktop"

    /** 镜像按顺序尝试：直连优先，随后 gh-proxy。 */
    private val HOSTS = listOf(
        "https://github.com",
        "https://gh-proxy.org/https://github.com",
        "https://ghfast.top/https://github.com",
    )
    private val lock = Any()

    data class Manifest(
        val version: Int,
        val asset: String,
        val sha256: String,
        val size: Long,
        val note: String,
    )

    data class Result(
        val ok: Boolean,
        val message: String,
        val updated: Boolean = false,
        val version: Int = 0,
    )

    private fun rawUrl(asset: String) =
        "https://github.com/$PATCH_REPO/releases/download/$PATCH_TAG/$asset"

    private fun currentVersion(context: Context): Int {
        val marker = File(ContainerPaths(context).rootfsDir, VERSION_MARKER)
        return if (marker.isFile) {
            marker.readText().trim().toIntOrNull() ?: BUILTIN_VERSION
        } else BUILTIN_VERSION
    }

    private fun httpGet(url: String, timeoutMs: Int): ByteArray {
        var conn: HttpURLConnection? = null
        try {
            conn = URL(url).openConnection() as HttpURLConnection
            conn.connectTimeout = timeoutMs
            conn.readTimeout = timeoutMs
            conn.instanceFollowRedirects = true
            conn.requestMethod = "GET"
            val code = conn.responseCode
            if (code !in 200..299) throw IOException("HTTP $code")
            return conn.inputStream.use { it.readBytes() }
        } finally {
            conn?.disconnect()
        }
    }

    private fun fetchWithFallback(asset: String, timeoutMs: Int, fast: Boolean): ByteArray {
        val raw = rawUrl(asset)
        val hosts = if (fast) HOSTS.take(2) else HOSTS
        var last: Throwable? = null
        for (host in hosts) {
            val url = if (host == "https://github.com") raw
            else raw.replace("https://github.com", host)
            try {
                return httpGet(url, timeoutMs)
            } catch (t: Throwable) {
                last = t
                Log.w(TAG, "fetch via $host failed: ${t.message}")
            }
        }
        throw last ?: IOException("all mirrors failed")
    }

    private fun parseManifest(bytes: ByteArray): Manifest {
        val json = JSONObject(String(bytes, Charsets.UTF_8))
        return Manifest(
            version = json.getInt("version"),
            asset = json.getString("asset"),
            sha256 = json.getString("sha256").lowercase(),
            size = json.getLong("size"),
            note = json.optString("note", ""),
        )
    }

    private fun sha256(bytes: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(bytes)
            .joinToString("") { "%02x".format(it) }

    /** 后台检查并应用补丁（内部开线程，结果回主线程）。供 UI 手动触发。 */
    fun checkAndApply(
        context: Context,
        force: Boolean = false,
        callback: ((Result) -> Unit)? = null,
    ) {
        Thread {
            val result = try {
                synchronized(lock) { doCheck(context.applicationContext, force, fast = false) }
            } catch (t: Throwable) {
                Log.e(TAG, "patch failed", t)
                Result(false, "修复失败：${t.message ?: t.javaClass.simpleName}")
            }
            if (callback != null) {
                Handler(Looper.getMainLooper()).post { callback(result) }
            }
        }.apply { name = "desktop-patch"; isDaemon = true }.start()
    }

    /**
     * 同步检查（fast 模式：只试 2 个镜像、清单 4s 超时）。供进入桌面前调用。
     * 没有新版本/无网络都会在数秒内返回，不阻塞桌面启动。
     */
    fun checkAndApplyBlocking(context: Context, force: Boolean = false): Result = try {
        synchronized(lock) { doCheck(context.applicationContext, force, fast = true) }
    } catch (t: Throwable) {
        Log.e(TAG, "patch check failed", t)
        Result(false, "修复失败：${t.message ?: t.javaClass.simpleName}")
    }

    private fun doCheck(context: Context, force: Boolean, fast: Boolean): Result {
        val manifest = try {
            parseManifest(fetchWithFallback(MANIFEST_ASSET, if (fast) 4_000 else 12_000, fast))
        } catch (t: Throwable) {
            // 没网或尚未发布补丁时静默跳过，绝不打扰用户
            Log.i(TAG, "no patch manifest: ${t.message}")
            return Result(true, "未获取到在线补丁，跳过")
        }

        val local = currentVersion(context)
        if (!force && manifest.version <= local) {
            return Result(true, "桌面已是最新 v$local")
        }

        val binary = fetchWithFallback(manifest.asset, 25_000, fast)
        if (binary.size.toLong() != manifest.size) {
            return Result(false, "补丁大小不符：${binary.size} != ${manifest.size}")
        }
        if (sha256(binary) != manifest.sha256) {
            return Result(false, "补丁校验失败（SHA256 不符），已放弃更新")
        }
        if (binary.size < 4 || binary[0] != 0x7f.toByte() || binary[1] != 0x45.toByte() ||
            binary[2] != 0x4c.toByte() || binary[3] != 0x46.toByte()) {
            return Result(false, "补丁不是合法的 ELF 可执行文件")
        }

        val rootfs = ContainerPaths(context).rootfsDir
        val binFile = File(rootfs, BIN_REL)
        val tmp = File(binFile.parentFile, "lite-desktop.patch.new")
        val bak = File(binFile.parentFile, "lite-desktop.patch.bak")
        binFile.parentFile?.mkdirs()

        tmp.writeBytes(binary)
        tmp.setReadable(true, false)
        tmp.setExecutable(true, false)

        if (binFile.isFile) {
            bak.delete()
            binFile.renameTo(bak)
        }
        if (!tmp.renameTo(binFile)) {
            if (bak.isFile) bak.renameTo(binFile) // 回滚
            return Result(false, "补丁安装失败（替换文件失败）")
        }
        binFile.setReadable(true, false)
        binFile.setExecutable(true, false)

        // 容器内 root chmod，确保 Husk shim 下 guest 可见执行位（127 教训）
        runCatching {
            LinuxContainerManager(context).executeContainerCommand(
                "chmod 0755 /opt/lite-desktop/bin/lite-desktop",
                timeoutMs = 30_000,
            )
        }

        File(rootfs, VERSION_MARKER).writeText("${manifest.version}\n")
        Log.i(TAG, "patch applied v${manifest.version}: ${manifest.note}")
        val notePart = if (manifest.note.isNotBlank()) "：${manifest.note}" else ""
        return Result(
            ok = true,
            message = "已修复到 v${manifest.version}$notePart（重启桌面生效）",
            updated = true,
            version = manifest.version,
        )
    }
}
