package com.ioshyper.gsi

import android.content.Intent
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
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.RandomAccessFile
import java.net.HttpURLConnection
import java.net.URL
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Locale
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.zip.ZipInputStream

class MainActivity : AppCompatActivity() {

    private lateinit var tvFormFactorBadge: TextView
    private lateinit var tvTelemetry: TextView
    private lateinit var tvLog: TextView
    private lateinit var toggleEngine: MaterialButtonToggleGroup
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
    private val downloading = AtomicBoolean(false)
    private val cancelDownload = AtomicBoolean(false)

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
        toggleEngine = findViewById(R.id.toggleEngine)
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

        toggleEngine.addOnButtonCheckedListener { _, _, isChecked ->
            if (isChecked) updateBadgesAndLabels()
        }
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

        btnDownload.setOnClickListener {
            if (downloading.get()) {
                cancelDownload.set(true)
                appendLog("Пауза загрузки IPSW (прогресс сохранён для докачки)...")
            } else {
                downloadAppleIpsw()
            }
        }
        btnLaunch.setOnClickListener { launchGuestOs() }

        appendLog("Android API Bridge активен на 127.0.0.1:8098")
        appendLog("Устройство: ${Build.MANUFACTURER} ${Build.MODEL} (${if (isPhysicalTablet) "Планшет -> iPad" else "Телефон -> iPhone"})")
        extractEmbeddedBase()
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
        cancelDownload.set(true)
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
        val engineLabel = if (toggleEngine.checkedButtonId == R.id.btnEngineNative) "Native" else "VM"
        btnLaunch.text = if (cfg.osTarget == "macos") "Запустить macOS ($engineLabel)" else "Запустить iOS (${cfg.deviceClass} • $engineLabel)"
        if (!downloading.get()) {
            btnDownload.text = if (cfg.osTarget == "macos") {
                "Скачать macOS IPSW с серверов Apple"
            } else {
                "Скачать iOS IPSW с серверов Apple"
            }
        }
    }

    private fun runtimeDir(): File {
        val dir = File(getExternalFilesDir(null) ?: filesDir, "ios-hyper-gsi")
        if (!dir.exists()) dir.mkdirs()
        return dir
    }

    /**
     * Unpacks the built-in boot base embedded directly inside the APK (assets/base/):
     * - boot/mach.development.bcm2837 (XNU 12377.121.6 kernel)
     * - boot/loader.efi (HakiOS 3 GB RAM UEFI loader)
     * - images/root26-darwin.apfs (/hakios ramdisk with gamemoded, android_bridged, installerd, TrollStore)
     * - bin/{gsi-switch.sh, init-ios-vm.sh, android-bridge-host.py, mkpayload.py}
     */
    private fun extractEmbeddedBase() {
        bg.execute {
            try {
                val outRoot = runtimeDir()
                val marker = File(outRoot, ".base-v4-extracted")
                val kernel = File(outRoot, "boot/mach.development.bcm2837")
                val qlibsDir = File(filesDir, "qemu-libs")
                if (marker.exists() && kernel.exists() && File(qlibsDir, "libgnutls.so").exists()) {
                    appendLog("Встроенная база готова: QEMU 11.1.4 + gsi-native + XNU 12377 + UEFI (без Termux!)")
                    return@execute
                }
                appendLog("Распаковка встроенного QEMU 11.1.4 + XNU + UEFI + Ramdisk...")
                copyAssetDir("base", outRoot)
                File(outRoot, "bin/test-ios-stage3").takeIf { it.exists() }?.let { src ->
                    src.copyTo(File(filesDir, "test-ios-stage3"), overwrite = true)
                }
                // Pure-Kotlin ZipInputStream extraction of QEMU shared libraries (works on every Android!)
                qlibsDir.mkdirs()
                ZipInputStream(BufferedInputStream(assets.open("qemu-libs.zip"), 65536)).use { zis ->
                    var entry = zis.nextEntry
                    val buf = ByteArray(65536)
                    while (entry != null) {
                        if (!entry.isDirectory) {
                            val outFile = File(qlibsDir, File(entry.name).name)
                            FileOutputStream(outFile).use { fos ->
                                while (true) {
                                    val n = zis.read(buf)
                                    if (n <= 0) break
                                    fos.write(buf, 0, n)
                                }
                            }
                        }
                        zis.closeEntry()
                        entry = zis.nextEntry
                    }
                }
                marker.writeText("ok\n")
                appendLog("Готово! QEMU 11.1.4 + gsi-native + XNU 12377 + UEFI встроены (Termux не нужен).")
            } catch (e: Exception) {
                appendLog("Ошибка распаковки встроенной базы: ${e.message}")
            }
        }
    }

    private fun copyAssetDir(assetPath: String, destDir: File) {
        val items = assets.list(assetPath) ?: return
        if (items.isEmpty()) {
            destDir.parentFile?.mkdirs()
            assets.open(assetPath).use { input ->
                FileOutputStream(destDir).use { output ->
                    input.copyTo(output)
                }
            }
            if (destDir.name.endsWith(".sh") || destDir.name.endsWith(".py")) {
                destDir.setExecutable(true, false)
            }
        } else {
            destDir.mkdirs()
            for (child in items) {
                copyAssetDir("$assetPath/$child", File(destDir, child))
            }
        }
    }

    private fun downloadAppleIpsw() {
        val cfg = currentConfig()
        val isMac = cfg.osTarget == "macos"
        val apiUrl = if (isMac) {
            "https://api.ipsw.me/v4/device/VirtualMac2,1?type=ipsw"
        } else {
            "https://api.ipsw.me/v4/device/iPhone12,1?type=ipsw"
        }

        downloading.set(true)
        cancelDownload.set(false)
        ui.post {
            btnDownload.text = "Пауза загрузки IPSW"
            progressDownload.visibility = View.VISIBLE
            progressDownload.isIndeterminate = true
        }
        appendLog("Запрашиваю актуальный ${if (isMac) "macOS" else "iOS"} IPSW с серверов Apple...")

        bg.execute {
            try {
                val metaConn = (URL(apiUrl).openConnection() as HttpURLConnection).apply {
                    connectTimeout = 15000
                    readTimeout = 15000
                }
                val metaJson = metaConn.inputStream.bufferedReader().use { it.readText() }
                val fw = JSONObject(metaJson).getJSONArray("firmwares").getJSONObject(0)
                val version = fw.getString("version")
                val buildId = fw.getString("buildid")
                val ipswUrl = fw.getString("url")
                val totalBytes = fw.optLong("filesize", 0L)

                val ipswDir = File(runtimeDir(), "ipsw").apply { mkdirs() }
                val outFile = File(ipswDir, "${if (isMac) "macos" else "ios"}-${version}-${buildId}.ipsw")
                val existing = if (outFile.exists()) outFile.length() else 0L

                appendLog(
                    String.format(
                        Locale.US,
                        "Найден %s %s (%s) — %.2f ГБ (CDN Apple)",
                        if (isMac) "macOS" else "iOS",
                        version,
                        buildId,
                        totalBytes / 1e9
                    )
                )

                if (totalBytes > 0 && existing >= totalBytes) {
                    appendLog("IPSW уже полностью скачан: ${outFile.name}")
                    return@execute
                }

                val conn = (URL(ipswUrl).openConnection() as HttpURLConnection).apply {
                    instanceFollowRedirects = true
                    connectTimeout = 15000
                    readTimeout = 30000
                    if (existing > 0) {
                        setRequestProperty("Range", "bytes=$existing-")
                        appendLog("Докачка с ${existing / (1024 * 1024)} МБ...")
                    }
                }
                val code = conn.responseCode
                val resuming = (code == 206 && existing > 0)
                val fullTotal = if (totalBytes > 0) totalBytes else (existing + conn.contentLengthLong)

                ui.post {
                    progressDownload.isIndeterminate = false
                    progressDownload.max = 100
                }

                RandomAccessFile(outFile, "rw").use { raf ->
                    if (resuming) raf.seek(existing) else raf.setLength(0)
                    BufferedInputStream(conn.inputStream, 65536).use { input ->
                        val buf = ByteArray(65536)
                        var written = if (resuming) existing else 0L
                        var lastUiMs = System.currentTimeMillis()
                        var lastBytes = written
                        while (!cancelDownload.get()) {
                            val n = input.read(buf)
                            if (n <= 0) break
                            raf.write(buf, 0, n)
                            written += n
                            val now = System.currentTimeMillis()
                            if (now - lastUiMs >= 600) {
                                val dtSec = (now - lastUiMs) / 1000.0
                                val mbps = if (dtSec > 0) ((written - lastBytes) / (1024.0 * 1024.0)) / dtSec else 0.0
                                val pct = if (fullTotal > 0) ((written * 100) / fullTotal).toInt() else 0
                                ui.post {
                                    progressDownload.progress = pct
                                    btnDownload.text = String.format(
                                        Locale.US,
                                        "Пауза (%d%% • %.1f МБ/с)",
                                        pct,
                                        mbps
                                    )
                                }
                                lastUiMs = now
                                lastBytes = written
                            }
                        }
                    }
                }

                if (cancelDownload.get()) {
                    appendLog("Загрузка поставлена на паузу (${outFile.length() / (1024 * 1024)} МБ сохранено).")
                } else {
                    appendLog("IPSW скачан: ${outFile.absolutePath}")
                }
            } catch (e: Exception) {
                appendLog("Ошибка загрузки IPSW: ${e.message}")
            } finally {
                downloading.set(false)
                ui.post {
                    progressDownload.visibility = View.GONE
                    updateBadgesAndLabels()
                }
            }
        }
    }

    private fun buildPayloadBin(outFile: File, kernel: File, ramdisk: File, cmdline: String) {
        val body = ByteArrayOutputStream()
        fun addEntry(name: String, data: ByteArray) {
            val hdr = ByteArray(24)
            val nb = name.toByteArray(Charsets.UTF_8)
            System.arraycopy(nb, 0, hdr, 0, minOf(nb.size, 15))
            ByteBuffer.wrap(hdr, 16, 8).order(ByteOrder.LITTLE_ENDIAN)
                .putInt(data.size)
                .putInt(0)
            body.write(hdr)
            body.write(data)
            val pad = (16 - (data.size % 16)) % 16
            if (pad > 0) body.write(ByteArray(pad))
        }
        addEntry("kernel", kernel.readBytes())
        addEntry("ramdisk", ramdisk.readBytes())
        addEntry("cmdline", (cmdline + "\u0000").toByteArray(Charsets.UTF_8))
        body.write(ByteArray(24))
        val bodyBytes = body.toByteArray()
        val topHdr = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
            .putInt(0x50554E58) // "XNUP"
            .putInt(bodyBytes.size)
            .array()
        FileOutputStream(outFile).use { fos ->
            fos.write(topHdr)
            fos.write(bodyBytes)
        }
    }

    private fun launchGuestOs() {
        val cfg = currentConfig()
        val dir = runtimeDir()
        val nativeDir = applicationInfo.nativeLibraryDir

        // 1. Native mode (gsi-native, ZERO QEMU)
        if (toggleEngine.checkedButtonId == R.id.btnEngineNative) {
            val nativeBin = File(nativeDir, "libgsi_native.so")
            val machoTarget = listOf(
                File(dir, "native/app.macho"),
                File(filesDir, "test-ios-stage3")
            ).firstOrNull { it.exists() }
            if (!nativeBin.exists() || machoTarget == null) {
                appendLog("Подожди 2 сек пока распакуется база...")
                return
            }
            appendLog("Запуск Native (gsi-native, без QEMU, MobileGestalt=${cfg.deviceClass})...")
            btnLaunch.isEnabled = false
            bg.execute {
                try {
                    val pb = ProcessBuilder(
                        nativeBin.absolutePath,
                        "--root", dir.absolutePath,
                        "--class", cfg.deviceClass,
                        machoTarget.absolutePath
                    ).redirectErrorStream(true)
                    val proc = pb.start()
                    proc.inputStream.bufferedReader().forEachLine { line -> appendLog(line) }
                    val code = proc.waitFor()
                    appendLog("Native-сессия завершена (код $code).")
                } catch (e: Exception) {
                    appendLog("Ошибка gsi-native: ${e.message}")
                } finally {
                    ui.post { btnLaunch.isEnabled = true }
                }
            }
            return
        }

        // 2. Built-in Standalone QEMU VM mode (ZERO Termux, ZERO Python, ZERO AVNC!)
        val qemuBin = File(nativeDir, "libqemu_system_aarch64.so")
        val qlibsDir = File(filesDir, "qemu-libs")
        val kernel = File(dir, "boot/mach.development.bcm2837")
        val loader = File(dir, "boot/loader.efi")
        val uefiFd = File(dir, "boot/QEMU_EFI.fd")
        val rootApfs = File(dir, "images/root26-darwin.apfs")
        val sysImg = listOf(
            File(dir, "images/system27.apfs"),
            File("/data/local/tmp/ios-hyper-vm-gsi/images/system27.apfs")
        ).firstOrNull { it.exists() }

        if (!qemuBin.exists() || !qlibsDir.exists() || !kernel.exists() || !uefiFd.exists()) {
            appendLog("Подожди пару секунд — распаковывается встроенный QEMU 11.1.4...")
            return
        }
        if (sysImg == null) {
            appendLog("Встроенный QEMU + XNU готовы, нужен system27.apfs в ${dir.absolutePath}/images/system27.apfs")
            return
        }

        appendLog("Запуск встроенного QEMU 11.1.4 (без Termux, 3 ГБ RAM, MTTCG)...")
        btnLaunch.isEnabled = false
        startActivity(Intent(this, DisplayActivity::class.java))

        bg.execute {
            try {
                val work = File(filesDir, "vm-run").apply { mkdirs() }
                val espBoot = File(work, "esp/EFI/BOOT").apply { mkdirs() }
                loader.copyTo(File(espBoot, "BOOTAA64.EFI"), overwrite = true)

                val varsFd = File(work, "vars.fd")
                if (!varsFd.exists() || varsFd.length() != 64L * 1024 * 1024) {
                    RandomAccessFile(varsFd, "rw").use { it.setLength(64L * 1024 * 1024) }
                }

                val hasKvm = File("/dev/kvm").canRead() && File("/dev/kvm").canWrite()
                val accel = if (hasKvm) "kvm" else "tcg,thread=multi,tb-size=512"
                val cpuModel = if (hasKvm) "host" else "max"
                val cpus = 4
                val mem = if (swGameMode.isChecked) "3G" else "4G"
                val mgArg = if (cfg.deviceClass.equals("iPad", true)) "mg_device_class=iPad" else ""
                val cmdline = "cpus=$cpus slto_us=30000000 tlto_us=30000000 virtio_net=1 virtio_input=1 virtio_blk=1 rd=md0 launchd_unsecure_cache=1 gpu=0 island=0 $mgArg"

                val payload = File(work, "payload.bin")
                buildPayloadBin(payload, kernel, rootApfs, cmdline)

                val args = listOf(
                    qemuBin.absolutePath,
                    "-M", "virt,gic-version=3",
                    "-cpu", cpuModel,
                    "-smp", cpus.toString(),
                    "-m", mem,
                    "-accel", accel,
                    "-drive", "if=pflash,format=raw,readonly=on,file=${uefiFd.absolutePath}",
                    "-drive", "if=pflash,format=raw,file=${varsFd.absolutePath}",
                    "-drive", "file=fat:rw:${File(work, "esp").absolutePath},format=raw,if=virtio",
                    "-device", "virtio-rng-pci",
                    "-device", "ramfb",
                    "-device", "loader,file=${payload.absolutePath},addr=0x50000000,force-raw=on",
                    "-display", "vnc=127.0.0.1:0",
                    "-serial", "file:${File(work, "ios-vm.log").absolutePath}",
                    "-global", "virtio-mmio.force-legacy=false",
                    "-netdev", "user,id=net0",
                    "-device", "virtio-net-device,netdev=net0",
                    "-device", "virtio-keyboard-device",
                    "-device", "virtio-tablet-device",
                    "-object", "iothread,id=io0",
                    "-drive", "file=${sysImg.absolutePath},format=raw,if=none,id=disk0,readonly=on,cache=unsafe,aio=threads",
                    "-device", "virtio-blk-device,drive=disk0,iothread=io0",
                    "-no-reboot"
                )
                val pb = ProcessBuilder(args).redirectErrorStream(true)
                pb.environment()["LD_LIBRARY_PATH"] = "${qlibsDir.absolutePath}:$nativeDir"
                pb.environment()["TMPDIR"] = work.absolutePath
                val proc = pb.start()
                proc.inputStream.bufferedReader().forEachLine { line -> appendLog(line) }
                val code = proc.waitFor()
                appendLog("QEMU завершён (код $code).")
            } catch (e: Exception) {
                appendLog("Ошибка запуска встроенного QEMU: ${e.message}")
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
