package com.ioshyper.gsi

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.os.Build
import android.os.Bundle
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.Socket
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Full-screen immersive standalone OS display (ZERO Android status bar / nav bar).
 * Connects directly to the local QEMU RFB/VNC framebuffer (127.0.0.1:5900) inside our APK
 * with zero external viewer apps required.
 * Hold Volume Up + Volume Down or press Back to return cleanly to Android.
 */
class DisplayActivity : AppCompatActivity(), SurfaceHolder.Callback {

    private lateinit var surfaceView: SurfaceView
    private val running = AtomicBoolean(false)
    private val ioExec = Executors.newSingleThreadExecutor()
    private val inputExec = Executors.newSingleThreadExecutor()

    @Volatile private var rfbOut: DataOutputStream? = null
    @Volatile private var fbWidth = 416
    @Volatile private var fbHeight = 896
    @Volatile private var fbBitmap: Bitmap? = null
    @Volatile private var statusText = "Запуск iOS 27.2 (XNU 12377)... ожидание экрана..."

    private var volUpDown = false
    private var volDnDown = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        // True standalone-OS fullscreen: hide Android status bar, nav bar, and draw into display cutout
        WindowCompat.setDecorFitsSystemWindows(window, false)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        hideSystemBars()

        surfaceView = SurfaceView(this).apply {
            holder.addCallback(this@DisplayActivity)
            setOnTouchListener { _, ev -> handleTouch(ev) }
        }
        setContentView(surfaceView)
    }

    private fun hideSystemBars() {
        val controller = WindowInsetsControllerCompat(window, window.decorView)
        controller.systemBarsBehavior =
            WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        controller.hide(WindowInsetsCompat.Type.systemBars())
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemBars()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP) volUpDown = true
        if (keyCode == KeyEvent.KEYCODE_VOLUME_DOWN) volDnDown = true
        if (volUpDown && volDnDown) {
            finish()
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent?): Boolean {
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP) volUpDown = false
        if (keyCode == KeyEvent.KEYCODE_VOLUME_DOWN) volDnDown = false
        return super.onKeyUp(keyCode, event)
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        running.set(true)
        renderFrame()
        ioExec.execute { rfbLoop() }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        renderFrame()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        running.set(false)
    }

    override fun onDestroy() {
        super.onDestroy()
        running.set(false)
        ioExec.shutdownNow()
        inputExec.shutdownNow()
    }

    private fun handleTouch(ev: MotionEvent): Boolean {
        val w = surfaceView.width
        val h = surfaceView.height
        if (w <= 0 || h <= 0) return false
        val dst = computeDestRect(w, h)
        val nx = ((ev.x - dst.left) / dst.width().coerceAtLeast(1)).coerceIn(0f, 1f)
        val ny = ((ev.y - dst.top) / dst.height().coerceAtLeast(1)).coerceIn(0f, 1f)
        val rx = (nx * fbWidth).toInt().coerceIn(0, fbWidth - 1)
        val ry = (ny * fbHeight).toInt().coerceIn(0, fbHeight - 1)
        val mask = when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_MOVE -> 1
            else -> 0
        }
        inputExec.execute {
            try {
                rfbOut?.let { out ->
                    synchronized(out) {
                        out.writeByte(5) // PointerEvent
                        out.writeByte(mask)
                        out.writeShort(rx)
                        out.writeShort(ry)
                        out.flush()
                    }
                }
            } catch (_: Exception) {
            }
        }
        return true
    }

    private fun computeDestRect(viewW: Int, viewH: Int): Rect {
        val srcAspect = fbWidth.toFloat() / fbHeight.coerceAtLeast(1).toFloat()
        val dstAspect = viewW.toFloat() / viewH.coerceAtLeast(1).toFloat()
        return if (srcAspect > dstAspect) {
            val h = (viewW / srcAspect).toInt()
            val top = (viewH - h) / 2
            Rect(0, top, viewW, top + h)
        } else {
            val w = (viewH * srcAspect).toInt()
            val left = (viewW - w) / 2
            Rect(left, 0, left + w, viewH)
        }
    }

    private fun renderFrame() {
        val holder = surfaceView.holder
        val canvas: Canvas = try {
            holder.lockCanvas() ?: return
        } catch (_: Exception) {
            return
        }
        try {
            canvas.drawColor(Color.BLACK)
            val bmp = fbBitmap
            if (bmp != null) {
                val dst = computeDestRect(canvas.width, canvas.height)
                canvas.drawBitmap(bmp, null, dst, null)
            } else {
                val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                    color = Color.WHITE
                    textSize = 36f
                    textAlign = Paint.Align.CENTER
                }
                canvas.drawText(statusText, canvas.width / 2f, canvas.height / 2f, paint)
            }
        } finally {
            try {
                holder.unlockCanvasAndPost(canvas)
            } catch (_: Exception) {
            }
        }
    }

    private fun rfbLoop() {
        while (running.get()) {
            try {
                Socket("127.0.0.1", 5900).use { sock ->
                    sock.tcpNoDelay = true
                    val inp = DataInputStream(BufferedInputStream(sock.getInputStream(), 65536))
                    val out = DataOutputStream(BufferedOutputStream(sock.getOutputStream(), 8192))
                    rfbOut = out

                    // 1. RFB handshake
                    val ver = ByteArray(12)
                    inp.readFully(ver)
                    out.write("RFB 003.008\n".toByteArray())
                    out.flush()

                    val secCount = inp.readUnsignedByte()
                    val secTypes = ByteArray(secCount)
                    inp.readFully(secTypes)
                    out.writeByte(1) // None auth
                    out.flush()
                    inp.readInt() // SecurityResult

                    // 2. ClientInit (shared=1)
                    out.writeByte(1)
                    out.flush()

                    // 3. ServerInit
                    fbWidth = inp.readUnsignedShort()
                    fbHeight = inp.readUnsignedShort()
                    val pf = ByteArray(16)
                    inp.readFully(pf)
                    val nameLen = inp.readInt()
                    if (nameLen > 0 && nameLen < 4096) {
                        val nb = ByteArray(nameLen)
                        inp.readFully(nb)
                    }

                    // 4. SetPixelFormat (32-bit BGRA little-endian)
                    synchronized(out) {
                        out.writeByte(0) // SetPixelFormat
                        out.writeByte(0); out.writeByte(0); out.writeByte(0)
                        out.writeByte(32) // bpp
                        out.writeByte(24) // depth
                        out.writeByte(0)  // little-endian
                        out.writeByte(1)  // true-color
                        out.writeShort(255); out.writeShort(255); out.writeShort(255)
                        out.writeByte(16); out.writeByte(8); out.writeByte(0)
                        out.writeByte(0); out.writeByte(0); out.writeByte(0)
                        // SetEncodings: Raw (0)
                        out.writeByte(2)
                        out.writeByte(0)
                        out.writeShort(1)
                        out.writeInt(0)
                        out.flush()
                    }

                    var pixels = IntArray(fbWidth * fbHeight)
                    fbBitmap = Bitmap.createBitmap(fbWidth, fbHeight, Bitmap.Config.ARGB_8888)
                    requestUpdate(out, false)

                    while (running.get()) {
                        when (inp.readUnsignedByte()) {
                            0 -> { // FramebufferUpdate
                                inp.readByte() // padding
                                val nRects = inp.readUnsignedShort()
                                for (r in 0 until nRects) {
                                    val rx = inp.readUnsignedShort()
                                    val ry = inp.readUnsignedShort()
                                    val rw = inp.readUnsignedShort()
                                    val rh = inp.readUnsignedShort()
                                    val enc = inp.readInt()
                                    if (enc == 0) { // Raw
                                        val rowBytes = ByteArray(rw * 4)
                                        for (y in 0 until rh) {
                                            inp.readFully(rowBytes)
                                            val dstY = ry + y
                                            if (dstY in 0 until fbHeight) {
                                                val base = dstY * fbWidth + rx
                                                for (x in 0 until rw) {
                                                    if (rx + x < fbWidth) {
                                                        val b = rowBytes[x * 4].toInt() and 0xFF
                                                        val g = rowBytes[x * 4 + 1].toInt() and 0xFF
                                                        val red = rowBytes[x * 4 + 2].toInt() and 0xFF
                                                        pixels[base + x] = (0xFF shl 24) or (red shl 16) or (g shl 8) or b
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                                fbBitmap?.setPixels(pixels, 0, fbWidth, 0, 0, fbWidth, fbHeight)
                                renderFrame()
                                requestUpdate(out, true)
                            }
                            2 -> Unit // Bell
                            3 -> { // ServerCutText
                                inp.skipBytes(3)
                                val len = inp.readInt()
                                if (len > 0) inp.skipBytes(len)
                            }
                        }
                    }
                }
            } catch (_: Exception) {
                rfbOut = null
                statusText = "Ожидание экрана iOS (127.0.0.1:5900)..."
                renderFrame()
                try { Thread.sleep(1000) } catch (_: InterruptedException) { break }
            }
        }
    }

    private fun requestUpdate(out: DataOutputStream, incremental: Boolean) {
        synchronized(out) {
            out.writeByte(3) // FramebufferUpdateRequest
            out.writeByte(if (incremental) 1 else 0)
            out.writeShort(0)
            out.writeShort(0)
            out.writeShort(fbWidth)
            out.writeShort(fbHeight)
            out.flush()
        }
    }
}
