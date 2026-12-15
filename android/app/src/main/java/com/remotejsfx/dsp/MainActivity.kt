package com.remotejsfx.dsp

import android.content.Intent
import android.os.Build
import android.os.Bundle
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity

class MainActivity : AppCompatActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val layout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(48, 64, 48, 48)
        }

        val info = TextView(this).apply {
            text = "RemoteJSFX DSP 处理器\n端口: 19876 (请用 adb forward tcp:19876 tcp:19876 连接)"
            textSize = 16f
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
            text = "停止 DSP 服务"
            setOnClickListener {
                stopService(Intent(this@MainActivity, DspForegroundService::class.java))
            }
        }

        layout.addView(info)
        layout.addView(startBtn)
        layout.addView(stopBtn)
        setContentView(layout)
    }
}
