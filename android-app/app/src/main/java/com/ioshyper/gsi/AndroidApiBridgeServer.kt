package com.ioshyper.gsi

import android.annotation.SuppressLint
import android.bluetooth.BluetoothManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.wifi.WifiManager
import android.os.BatteryManager
import android.os.Build
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import org.json.JSONObject
import java.io.BufferedReader
import java.io.InputStreamReader
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Real Android API Hardware Bridge running on 127.0.0.1:8098.
 * The iOS/macOS guest (android_bridged) reaches this via QEMU user-NAT http://10.0.2.2:8098.
 * Exposes live Battery, Temperature, Wi-Fi, Bluetooth, Gyroscope, Accelerometer,
 * and Tablet/Phone MobileGestalt identity.
 */
class AndroidApiBridgeServer(
    private val context: Context,
    private val port: Int = 8098,
    private val configProvider: () -> BridgeConfig
) : SensorEventListener {

    data class BridgeConfig(
        val osTarget: String,
        val uefiMode: String,
        val deviceClass: String,
        val metalEnabled: Boolean,
        val storefrontEnabled: Boolean,
        val tempRootEnabled: Boolean
    )

    data class TelemetrySnapshot(
        val batteryPct: Int,
        val charging: Boolean,
        val tempC: Float,
        val wifiConnected: Boolean,
        val wifiLinkMbps: Int,
        val wifiRssi: Int,
        val btEnabled: Boolean,
        val btBondedCount: Int,
        val gyroX: Float,
        val gyroY: Float,
        val gyroZ: Float,
        val accelX: Float,
        val accelY: Float,
        val accelZ: Float
    )

    private val running = AtomicBoolean(false)
    private var serverSocket: ServerSocket? = null
    private val executor = Executors.newCachedThreadPool()
    private val sensorManager = context.getSystemService(Context.SENSOR_SERVICE) as SensorManager

    @Volatile var gyroX = 0f
    @Volatile var gyroY = 0f
    @Volatile var gyroZ = 0f
    @Volatile var accelX = 0f
    @Volatile var accelY = 0f
    @Volatile var accelZ = 0f

    fun start() {
        if (!running.compareAndSet(false, true)) return
        sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE)?.let {
            sensorManager.registerListener(this, it, SensorManager.SENSOR_DELAY_UI)
        }
        sensorManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)?.let {
            sensorManager.registerListener(this, it, SensorManager.SENSOR_DELAY_UI)
        }
        executor.execute {
            try {
                val ss = ServerSocket(port, 16, InetAddress.getByName("127.0.0.1"))
                serverSocket = ss
                while (running.get()) {
                    val client = ss.accept()
                    executor.execute { handleClient(client) }
                }
            } catch (_: Exception) {
            }
        }
    }

    fun stop() {
        running.set(false)
        sensorManager.unregisterListener(this)
        try {
            serverSocket?.close()
        } catch (_: Exception) {
        }
        serverSocket = null
    }

    override fun onSensorChanged(event: SensorEvent) {
        when (event.sensor.type) {
            Sensor.TYPE_GYROSCOPE -> {
                gyroX = event.values[0]
                gyroY = event.values[1]
                gyroZ = event.values[2]
            }
            Sensor.TYPE_ACCELEROMETER -> {
                accelX = event.values[0]
                accelY = event.values[1]
                accelZ = event.values[2]
            }
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit

    @SuppressLint("MissingPermission")
    fun snapshot(): TelemetrySnapshot {
        val battIntent = context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        val level = battIntent?.getIntExtra(BatteryManager.EXTRA_LEVEL, 100) ?: 100
        val scale = battIntent?.getIntExtra(BatteryManager.EXTRA_SCALE, 100) ?: 100
        val pct = if (scale > 0) (level * 100) / scale else 100
        val status = battIntent?.getIntExtra(BatteryManager.EXTRA_STATUS, -1) ?: -1
        val charging = status == BatteryManager.BATTERY_STATUS_CHARGING ||
            status == BatteryManager.BATTERY_STATUS_FULL
        val tempTenths = battIntent?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 300) ?: 300
        val tempC = tempTenths / 10.0f

        var wifiConnected = false
        var linkMbps = 0
        var rssi = -127
        try {
            val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
            val caps = cm.getNetworkCapabilities(cm.activeNetwork)
            wifiConnected = caps?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true ||
                caps?.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) == true
            val wm = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
            @Suppress("DEPRECATION")
            val info = wm.connectionInfo
            if (info != null) {
                linkMbps = info.linkSpeed
                rssi = info.rssi
            }
        } catch (_: Exception) {
        }

        var btEnabled = false
        var bonded = 0
        try {
            val bm = context.getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager
            val adapter = bm.adapter
            if (adapter != null) {
                btEnabled = adapter.isEnabled
                bonded = try { adapter.bondedDevices?.size ?: 0 } catch (_: SecurityException) { 0 }
            }
        } catch (_: Exception) {
        }

        return TelemetrySnapshot(
            batteryPct = pct,
            charging = charging,
            tempC = tempC,
            wifiConnected = wifiConnected,
            wifiLinkMbps = linkMbps,
            wifiRssi = rssi,
            btEnabled = btEnabled,
            btBondedCount = bonded,
            gyroX = gyroX,
            gyroY = gyroY,
            gyroZ = gyroZ,
            accelX = accelX,
            accelY = accelY,
            accelZ = accelZ
        )
    }

    private fun vibrateHost(ms: Long) {
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                val vm = context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as VibratorManager
                vm.defaultVibrator.vibrate(VibrationEffect.createOneShot(ms, VibrationEffect.DEFAULT_AMPLITUDE))
            } else {
                @Suppress("DEPRECATION")
                val v = context.getSystemService(Context.VIBRATOR_SERVICE) as Vibrator
                v.vibrate(VibrationEffect.createOneShot(ms, VibrationEffect.DEFAULT_AMPLITUDE))
            }
        } catch (_: Exception) {
        }
    }

    private fun handleClient(socket: Socket) {
        socket.use { s ->
            try {
                s.soTimeout = 2000
                val reader = BufferedReader(InputStreamReader(s.getInputStream()))
                val requestLine = reader.readLine() ?: return
                val parts = requestLine.split(" ")
                if (parts.size < 2) return
                val method = parts[0]
                val path = parts[1].substringBefore("?")

                val snap = snapshot()
                val cfg = configProvider()
                val json = when (path) {
                    "/v1/health" -> JSONObject()
                        .put("ok", true)
                        .put("android", true)
                        .put("platform", "android-apk")
                        .put("ts", System.currentTimeMillis() / 1000)

                    "/v1/device" -> JSONObject()
                        .put("platform", "android")
                        .put("model", Build.MODEL)
                        .put("manufacturer", Build.MANUFACTURER)
                        .put("soc", if (Build.VERSION.SDK_INT >= 31) Build.SOC_MODEL else Build.HARDWARE)
                        .put("android_version", Build.VERSION.RELEASE)
                        .put("sdk", Build.VERSION.SDK_INT)
                        .put("cpus", Runtime.getRuntime().availableProcessors())
                        .put("mobile_gestalt_class", cfg.deviceClass)
                        .put("os_target", cfg.osTarget)
                        .put("uefi_mode", cfg.uefiMode)
                        .put("metal_bridge", cfg.metalEnabled)
                        .put("storefront", cfg.storefrontEnabled)
                        .put("temproot", cfg.tempRootEnabled)

                    "/v1/battery" -> JSONObject()
                        .put("percentage", snap.batteryPct)
                        .put("charging", snap.charging)
                        .put("temperature_c", snap.tempC.toDouble())
                        .put("source", "android-apk-battery-manager")

                    "/v1/network" -> JSONObject()
                        .put("connected", snap.wifiConnected)
                        .put("link_speed_mbps", snap.wifiLinkMbps)
                        .put("rssi", snap.wifiRssi)
                        .put("source", "android-apk-wifi-manager")

                    "/v1/bluetooth" -> JSONObject()
                        .put("enabled", snap.btEnabled)
                        .put("bonded_count", snap.btBondedCount)
                        .put("source", "android-apk-bluetooth-manager")

                    "/v1/sensors" -> JSONObject()
                        .put("gyroscope", JSONObject()
                            .put("x", snap.gyroX.toDouble())
                            .put("y", snap.gyroY.toDouble())
                            .put("z", snap.gyroZ.toDouble()))
                        .put("accelerometer", JSONObject()
                            .put("x", snap.accelX.toDouble())
                            .put("y", snap.accelY.toDouble())
                            .put("z", snap.accelZ.toDouble()))
                        .put("temperature_c", snap.tempC.toDouble())
                        .put("source", "android-apk-sensor-manager")

                    "/v1/vibrate" -> {
                        if (method == "POST") vibrateHost(45L)
                        JSONObject().put("ok", true)
                    }

                    else -> null
                }

                val out = s.getOutputStream()
                if (json == null) {
                    val body = """{"error":"not_found"}""".toByteArray()
                    out.write("HTTP/1.0 404 Not Found\r\nContent-Type: application/json\r\nContent-Length: ${body.size}\r\n\r\n".toByteArray())
                    out.write(body)
                } else {
                    val body = json.toString().toByteArray()
                    out.write("HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nContent-Length: ${body.size}\r\n\r\n".toByteArray())
                    out.write(body)
                }
                out.flush()
            } catch (_: Exception) {
            }
        }
    }
}
