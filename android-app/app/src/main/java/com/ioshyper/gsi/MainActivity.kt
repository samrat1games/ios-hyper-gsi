package com.ioshyper.gsi

import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.View
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.button.MaterialButton
import com.google.android.material.button.MaterialButtonToggleGroup
import com.google.android.material.materialswitch.MaterialSwitch
import com.google.android.material.progressindicator.LinearProgressIndicator
import java.io.BufferedInputStream
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.Locale
import java.util.concurrent.Executors
import java.util.zip.ZipInputStream

class MainActivity : AppCompatActivity() {

    private lateinit var tvFormFactorBadge: TextView
    private lateinit var tvTelemetry: TextView
    private lateinit var tvLog: TextView
    private lateinit var toggleOs: MaterialButtonToggleGroup
    private lateinit var toggleUefi: MaterialButtonToggleGroup
    private lateinit var toggleDeviceClass: MaterialButtonToggleGroup
    private lateinit var swTempRoot: MaterialSwitch
    private lateinit var swMetal: MaterialSwitch
    private lateinit var swStore: MaterialSwitch
    private lateinit var swGameMode: MaterialSwitch
    private lateinit var btnLaunch: MaterialButton
    private lateinit var btnDownload: MaterialButton
    private lateinit var progressDownload: LinearProgressIndicator

    private lateinit var bridgeServer: AndroidApiBridgeServer
    private val bg = Executors.newSingleThreadExecutor()
    private val ui = Handler(Looper.getMainLooper())
    private val logLines = ArrayDeque<String>()

    private val isPhysicalTablet: Boolean
        get() = resources.configuration.smallestScreenWidthDp >= 600

    private val telemetryTicker = object : Runnable {
        override fun run() {
            val s = bridgeServer.snapshot()
            val wifiStr = if (s.wifiConnected) "ON (${s.wifiLinkMbps} Mbps, ${s.wifiRssi} dBm)" else "OFF"
            val btStr = if (s.btEnabled) "ON (пар: ${s.btBondedCount})" else "OFF"
            val chgStr = if (s.charging) "зарядка" else "батарея"
            tvTelemetry.text = String.format(
                Locale.US,
                "Батарея: %d%% (%s) | Темп: %.1f°C\n" +
                    "Wi-Fi: %s\n" +
                    "Bluetooth: %s\n" +
                    "Гироскоп: X=%.2f Y=%.2f Z=%.2f\n" +
                    "Акселерометр: X=%.2f Y=%.2f Z=%.2f",
                s.batteryPct, chgStr, s.tempC,
                wifiStr, btStr,
                s.gyroX, s.gyroY, s.gyroZ,
                s.accelX, s.accelY, s.accelZ
            )
            ui.postDelayed(this, 800)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        tvFormFactorBadge = findViewById(R.id.tvFormFactorBadge)
        tvTelemetry = findViewById(R.id.tvTelemetry)
        tvLog = findViewById(R.id.tvLog)
        toggleOs = findViewById(R.id.toggleOs)
        toggleUefi = findViewById(R.id.toggleUefi)
        toggleDeviceClass = findViewById(R.id.toggleDeviceClass)
        swTempRoot = findViewById(R.id.swTempRoot)
        swMetal = findViewById(R.id.swMetal)
        swStore = findViewById(R.id.swStore)
        swGameMode = findViewById(R.id.swGameMode)
        btnLaunch = findViewById(R.id.btnLaunch)
        btnDownload = findViewById(R.id.btnDownload)
        progressDownload = findViewById(R.id.progressDownload)

        bridgeServer = AndroidApiBridgeServer(this, 8098) { currentConfig() }
        bridgeServer.start()

        updateBadgesAndLabels()

        toggleOs.addOnButtonCheckedListener { _, checkedId, isChecked ->
            if (isChecked) {
                if (checkedId == R.id.btnOsMacos) {
                    toggleUefi.check(R.id.btnUefiUnixnu)
                }
                updateBadgesAndLabels()
            }
        }
        toggleUefi.addOnButtonCheckedListener { _, _, isChecked ->
            if (isChecked) updateBadgesAndLabels()
        }
        toggleDeviceClass.addOnButtonCheckedListener { _, _, isChecked ->
            if (isChecked) updateBadgesAndLabels()
        }

        btnDownload.setOnClickListener { downloadFromServers() }
        btnLaunch.setOnClickListener { launchGuestOs() }

        appendLog("Android API Bridge запущен на 127.0.0.1:8098")
        appendLog("Устройство: ${Build.MANUFACTURER} ${Build.MODEL} (${if (isPhysicalTablet) "Планшет -> iPad" else "Телефон -> iPhone"})")
    }

    override fun onResume() {
        super.onResume()
        ui.post(telemetryTicker)
    }

    override fun onPause() {
        super.onPause()
        ui.removeCallbacks(telemetryTicker)
    }

    override fun onDestroy() {
        super.onDestroy()
        bridgeServer.stop()
        bg.shutdownNow()
    }

    private fun resolvedDeviceClass(): String {
        return when (toggleDeviceClass.checkedButtonId) {
            R.id.btnClassIpad -> "iPad"
            R.id.btnClassIphone -> "iPhone"
            else -> if (isPhysicalTablet) "iPad" else "iPhone"
        }
    }

    private fun currentConfig(): AndroidApiBridgeServer.BridgeConfig {
        val osTarget = if (toggleOs.checkedButtonId == R.id.btnOsMacos) "macos" else "ios"
        val uefiMode = if (toggleUefi.checkedButtonId == R.id.btnUefiUnixnu) "unixnu" else "hakios"
        return AndroidApiBridgeServer.BridgeConfig(
            osTarget = osTarget,
            uefiMode = uefiMode,
            deviceClass = resolvedDeviceClass(),
            metalEnabled = swMetal.isChecked,
            storefrontEnabled = swStore.isChecked,
            tempRootEnabled = swTempRoot.isChecked
        )
    }

    private fun updateBadgesAndLabels() {
        val cfg = currentConfig()
        val formLabel = if (isPhysicalTablet) "Планшет" else "Телефон"
        tvFormFactorBadge.text = "$formLabel (${resources.configuration.smallestScreenWidthDp}dp) • MobileGestalt: ${cfg.deviceClass} • UEFI: ${cfg.uefiMode.uppercase(Locale.US)}"
        btnLaunch.text = if (cfg.osTarget == "macos") "Запустить macOS (UniXNU)" else "Запустить iOS (${cfg.deviceClass})"
    }

    private fun runtimeDir(): File {
        val dir = File(getExternalFilesDir(null) ?: filesDir, "ios-hyper-gsi")
        if (!dir.exists()) dir.mkdirs()
        return dir
    }

    private fun downloadFromServers() {
        val cfg = currentConfig()
        val urlStr = if (cfg.osTarget == "macos" || cfg.uefiMode == "unixnu") {
            "https://github.com/UniXNU/UniXNU/archive/refs/heads/main.zip"
        } else {
            "https://github.com/samrat1games/ios-hyper-gsi/archive/refs/heads/main.zip"
        }
        val targetName = if (cfg.osTarget == "macos" || cfg.uefiMode == "unixnu") "unixnu-main.zip" else "ios-hyper-gsi-main.zip"

        btnDownload.isEnabled = false
        progressDownload.visibility = View.VISIBLE
        progressDownload.isIndeterminate = true
        appendLog("Скачиваю с GitHub: $urlStr")

        bg.execute {
            try {
                val outDir = runtimeDir()
                val zipFile = File(outDir, targetName)
                val conn = (URL(urlStr).openConnection() as HttpURLConnection).apply {
                    instanceFollowRedirects = true
                    connectTimeout = 15000
                    readTimeout = 30000
                }
                val total = conn.contentLengthLong
                if (total > 0) {
                    ui.post {
                        progressDownload.isIndeterminate = false
                        progressDownload.max = 100
                    }
                }
                BufferedInputStream(conn.inputStream).use { input ->
                    FileOutputStream(zipFile).use { output ->
                        val buf = ByteArray(16384)
                        var downloaded = 0L
                        while (true) {
                            val n = input.read(buf)
                            if (n <= 0) break
                            output.write(buf, 0, n)
                            downloaded += n
                            if (total > 0) {
                                val pct = ((downloaded * 100) / total).toInt()
                                ui.post { progressDownload.progress = pct }
                            }
                        }
                    }
                }
                appendLog("Скачано: ${zipFile.name} (${zipFile.length() / 1024} КБ). Распаковываю...")
                unzip(zipFile, outDir)
                appendLog("Готово! Файлы распакованы в ${outDir.absolutePath}")
            } catch (e: Exception) {
                appendLog("Ошибка загрузки: ${e.message}")
            } finally {
                ui.post {
                    btnDownload.isEnabled = true
                    progressDownload.visibility = View.GONE
                }
            }
        }
    }

    private fun unzip(zipFile: File, destDir: File) {
        ZipInputStream(BufferedInputStream(zipFile.inputStream())).use { zis ->
            var entry = zis.nextEntry
            while (entry != null) {
                val outFile = File(destDir, entry.name)
                if (!outFile.canonicalPath.startsWith(destDir.canonicalPath)) {
                    throw SecurityException("Zip traversal blocked")
                }
                if (entry.isDirectory) {
                    outFile.mkdirs()
                } else {
                    outFile.parentFile?.mkdirs()
                    FileOutputStream(outFile).use { fos -> zis.copyTo(fos) }
                    if (outFile.name.endsWith(".sh") || outFile.name.endsWith(".py")) {
                        outFile.setExecutable(true, false)
                    }
                }
                zis.closeEntry()
                entry = zis.nextEntry
            }
        }
    }

    private fun launchGuestOs() {
        val cfg = currentConfig()
        val dir = runtimeDir()
        val envFile = File(dir, "runtime.env")
        val envContent = buildString {
            appendLine("OS_TARGET=${cfg.osTarget}")
            appendLine("UEFI_MODE=${cfg.uefiMode}")
            appendLine("DEVICE_CLASS=${cfg.deviceClass.lowercase(Locale.US)}")
            appendLine("MG_DEVICE_CLASS=${cfg.deviceClass}")
            appendLine("QEMU_MEMORY=${if (swGameMode.isChecked) "3G" else "4G"}")
            appendLine("METAL_BRIDGE=${if (cfg.metalEnabled) "1" else "0"}")
            appendLine("STOREFRONT=${if (cfg.storefrontEnabled) "1" else "0"}")
            appendLine("USE_TEMPROOT=${if (cfg.tempRootEnabled) "1" else "0"}")
            appendLine("ANDROID_BRIDGE_URL=http://10.0.2.2:8098")
        }
        envFile.writeText(envContent)

        appendLog("Конфиг записан: OS=${cfg.osTarget}, UEFI=${cfg.uefiMode}, MobileGestalt=${cfg.deviceClass}, TempRoot=${cfg.tempRootEnabled}")

        val switcher = listOf(
            File("/data/local/tmp/ios-hyper-vm-gsi/bin/gsi-switch.sh"),
            File(dir, "ios-hyper-gsi-main/gsi/gsi-switch.sh"),
            File(dir, "bin/gsi-switch.sh")
        ).firstOrNull { it.exists() }

        if (switcher == null) {
            appendLog("Рантайм не найден локально — нажми «Скачать с серверов (GitHub)» или положи бандл в /data/local/tmp/ios-hyper-vm-gsi/")
            return
        }

        btnLaunch.isEnabled = false
        bg.execute {
            try {
                val cmd = "set -a; . '${envFile.absolutePath}'; set +a; sh '${switcher.absolutePath}'"
                val pb = if (cfg.tempRootEnabled) {
                    appendLog("Запуск через Temp Root (su -c)...")
                    ProcessBuilder("su", "-c", cmd)
                } else {
                    appendLog("Запуск без root (user shell)...")
                    ProcessBuilder("sh", "-c", cmd)
                }
                pb.redirectErrorStream(true)
                val proc = pb.start()
                proc.inputStream.bufferedReader().forEachLine { line ->
                    appendLog(line)
                }
                val code = proc.waitFor()
                appendLog("Сессия завершена (код $code).")
            } catch (e: Exception) {
                appendLog("Не удалось запустить (${if (cfg.tempRootEnabled) "проверь su/temproot" else "shell"}): ${e.message}")
            } finally {
                ui.post { btnLaunch.isEnabled = true }
            }
        }
    }

    private fun appendLog(msg: String) {
        ui.post {
            logLines.addLast(msg)
            while (logLines.size > 16) logLines.removeFirst()
            tvLog.text = logLines.joinToString("\n")
        }
    }
}
