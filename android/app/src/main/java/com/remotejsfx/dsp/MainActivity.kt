package com.remotejsfx.dsp

import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import java.util.Locale
import kotlin.math.max

class MainActivity : AppCompatActivity() {

    companion object {
        init {
            System.loadLibrary("remotejsfx_dsp")
        }
    }

    external fun getDspStats(): DoubleArray

    private val handler = Handler(Looper.getMainLooper())
    private lateinit var statusView: TextView
    private lateinit var statsView: TextView

    private val pollRunnable = object : Runnable {
        override fun run() {
            val stats = getDspStats()
            if (stats.size >= 6) {
                val running = stats[0] > 0.5
                val connected = stats[1] > 0.5
                val cpuLoad = stats[2]
                val headroom = max(0.0, 100.0 - cpuLoad)
                val latencyMs = stats[3]
                val instances = stats[4].toInt()
                val packets = stats[5].toLong()

                statusView.text = when {
                    !running -> "状态：服务未启动"
                    connected -> "状态：已连接电脑 (USB 19876)"
                    else -> "状态：等待电脑连接 (adb forward tcp:19876 tcp:19876)"
                }
                statusView.setTextColor(
                    when {
                        connected -> Color.parseColor("#4CAF50")
                        running -> Color.parseColor("#FFC107")
                        else -> Color.parseColor("#B0BEC5")
                    }
                )

                statsView.text = String.format(
                    Locale.US,
                    "DSP 平均占用:  %.1f %%\n" +
                    "剩余可用算力:  %.1f %%\n" +
                    "单块处理耗时:  %.2f ms\n" +
                    "活跃 JSFX 数:  %d\n" +
                    "已处理音频块:  %d",
                    cpuLoad, headroom, latencyMs, instances, packets
                )
            }
            handler.postDelayed(this, 450)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val layout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#12151A"))
            setPadding(48, 64, 48, 48)
        }

        val title = TextView(this).apply {
            text = "RemoteJSFX 外部 DSP 处理器"
            textSize = 20f
            setTypeface(null, Typeface.BOLD)
            setTextColor(Color.WHITE)
            setPadding(0, 0, 0, 24)
        }

        statusView = TextView(this).apply {
            text = "状态：服务未启动"
            textSize = 15f
            setTextColor(Color.parseColor("#B0BEC5"))
            setPadding(0, 0, 0, 32)
        }

        statsView = TextView(this).apply {
            text = "DSP 平均占用:  0.0 %\n剩余可用算力:  100.0 %\n单块处理耗时:  0.00 ms\n活跃 JSFX 数:  0\n已处理音频块:  0"
            textSize = 17f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#E0E6ED"))
            setBackgroundColor(Color.parseColor("#1E232B"))
            setPadding(36, 36, 36, 36)
        }

        val btnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 40, 0, 0)
        }

        val startBtn = Button(this).apply {
            text = "启动 DSP 服务"
            setOnClickListener {
                val intent = Intent(this@MainActivity, DspForegroundService::class.java)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    startForegroundService(intent)
                } else {
                    startService(intent)
                }
            }
        }

        val stopBtn = Button(this).apply {
            text = "停止服务"
            setOnClickListener {
                stopService(Intent(this@MainActivity, DspForegroundService::class.java))
            }
        }

        btnRow.addView(startBtn)
        btnRow.addView(stopBtn)

        layout.addView(title)
        layout.addView(statusView)
        layout.addView(statsView)
        layout.addView(btnRow)
        setContentView(layout)
    }

    override fun onResume() {
        super.onResume()
        handler.post(pollRunnable)
    }

    override fun onPause() {
        super.onPause()
        handler.removeCallbacks(pollRunnable)
    }
}
