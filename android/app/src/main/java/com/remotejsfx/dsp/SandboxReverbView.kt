package com.remotejsfx.dsp

import android.content.Context
import android.content.res.Configuration
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView
import java.util.Locale
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min

class SandboxReverbView(
    context: Context,
    private val onParamsChanged: (FloatArray) -> Unit,
    private val onMaterialsChanged: (Int, Int, Int, Int) -> Unit,
    private val onPolygonChanged: (FloatArray, FloatArray) -> Unit,
    private val onQualityModeChanged: (Int) -> Unit = {},
    private val onWallMaterialsChanged: (IntArray) -> Unit = {},
    private val onOpeningsChanged: (Int, IntArray, IntArray, IntArray, FloatArray, FloatArray, FloatArray) -> Unit = { _, _, _, _, _, _, _ -> },
    private val onObstaclesChanged: (Int, IntArray, IntArray, FloatArray, FloatArray, FloatArray, FloatArray, FloatArray) -> Unit = { _, _, _, _, _, _, _, _ -> },
    private val onTriggerTest: (Int) -> Unit,
    private val onRequestMetrics: () -> FloatArray?
) : LinearLayout(context) {

    data class RoomPreset(
        val name: String,
        val w: Float, val d: Float, val h: Float,
        val wallMat: Int, val floorMat: Int, val ceilMat: Int, val ceilShape: Int,
        val clutter: Float, val wet: Float
    )

    private data class RayPulse(var dist: Float, val intensity: Float, val isR: Boolean, val maxDist: Float)
    private data class ClutterItem(val x: Float, val z: Float, val rM: Float)
    private data class ItemDef(
        val name: String, val shape: Int, val mat: Int,
        val isCeil: Boolean, val hasClutter: Boolean,
        val wallMount: Boolean, val wallSnap: Boolean,
        val defRx: Float, val defRz: Float,
        val minRx: Float, val maxRx: Float,
        val minRz: Float, val maxRz: Float,
        val sceneMask: Int
    )

    companion object {
        val MAT_NAMES = arrayOf("混凝土", "瓷砖", "石膏板", "木板", "玻璃", "吸音棉", "厚窗帘")
        val MAT_COLORS = intArrayOf(
            Color.parseColor("#64748B"), Color.parseColor("#22D3EE"), Color.parseColor("#CBD5E1"),
            Color.parseColor("#D97706"), Color.parseColor("#38BDF8"), Color.parseColor("#34D399"),
            Color.parseColor("#C084FC")
        )
        private val ITEM_CATALOG = arrayOf(
            ItemDef("马桶",   1, 1, false, false, true,  false, 0.21f, 0.34f, 0.18f, 0.24f, 0.30f, 0.39f, 0x0001),
            ItemDef("洗漱台", 1, 1, false, false, true,  false, 0.45f, 0.27f, 0.30f, 0.75f, 0.22f, 0.32f, 0x0001),
            ItemDef("浴缸",   1, 1, false, false, false, true,  0.85f, 0.40f, 0.65f, 0.95f, 0.35f, 0.45f, 0x0001),
            ItemDef("玻璃隔", 1, 4, false, false, false, true,  0.55f, 0.04f, 0.35f, 1.20f, 0.03f, 0.06f, 0x0029),
            ItemDef("电视",   1, 4, false, false, true,  false, 0.68f, 0.05f, 0.42f, 1.45f, 0.04f, 0.08f, 0x0026),
            ItemDef("沙发",   1, 6, false, false, false, true,  1.05f, 0.45f, 0.65f, 1.65f, 0.38f, 0.55f, 0x002E),
            ItemDef("床",     1, 6, false, false, false, true,  0.90f, 1.00f, 0.60f, 1.10f, 0.95f, 1.10f, 0x0002),
            ItemDef("茶几",   1, 3, false, true,  false, false, 0.60f, 0.35f, 0.35f, 0.95f, 0.25f, 0.55f, 0x0026),
            ItemDef("柜子",   1, 3, false, false, false, true,  0.75f, 0.28f, 0.40f, 1.40f, 0.20f, 0.38f, 0x01EE),
            ItemDef("吊灯",   0, 4, true,  false, false, false, 0.38f, 0.38f, 0.15f, 0.80f, 0.15f, 0.80f, 0x01FF),
            ItemDef("柱子",   0, 0, false, false, false, false, 0.45f, 0.45f, 0.18f, 2.00f, 0.18f, 2.00f, 0x01E8),
            ItemDef("汽车",   1, 0, false, false, false, false, 0.92f, 2.30f, 0.85f, 1.05f, 2.00f, 2.65f, 0x00C0)
        )
        val CEIL_NAMES = arrayOf("平顶", "人字顶", "圆拱顶")
        val MIC_NAMES = arrayOf("Binaural", "ORTF", "AB", "XY", "MS", "Mono")
        val PRESETS = arrayOf(
            RoomPreset("小浴室",     2.6f,  3.0f,  2.5f, 1, 1, 1, 0, 0.00f, 0.65f),
            RoomPreset("卧室",       4.0f,  4.8f,  2.8f, 2, 3, 2, 0, 0.00f, 0.45f),
            RoomPreset("客厅",       6.0f,  8.2f,  3.0f, 2, 3, 2, 0, 0.00f, 0.50f),
            RoomPreset("走廊",       2.4f, 16.0f,  2.9f, 2, 1, 2, 0, 0.00f, 0.62f),
            RoomPreset("楼梯井",     3.4f,  5.4f,  9.2f, 0, 0, 0, 2, 0.00f, 0.72f),
            RoomPreset("大厅",      18.0f, 28.0f, 10.5f, 3, 1, 2, 1, 0.00f, 0.74f),
            RoomPreset("车库",       6.5f,  7.5f,  2.8f, 0, 0, 0, 0, 0.00f, 0.68f),
            RoomPreset("地下停车场",26.0f, 36.0f,  3.0f, 0, 0, 0, 0, 0.00f, 0.76f),
            RoomPreset("空厂房",    18.0f, 24.0f,  9.0f, 0, 0, 0, 1, 0.00f, 0.78f)
        )
    }

    // Room & acoustic state
    private var roomW = 5.5f
    private var roomD = 7.0f
    private var roomH = 3.0f
    private var srcX = 2.75f
    private var srcZ = 2.0f
    private var srcY = 1.4f
    private var srcWidth = 1.2f
    private var micX = 2.75f
    private var micZ = 5.0f
    private var micY = 1.5f
    private var micYaw = 0.0f
    private var srcYaw = 0.0f
    private var clutter = 0.20f
    private var wet = 0.55f
    private var dry = 0.85f
    private var sourceMode = 0 // 0=Mono, 1=Stereo L/R
    private var micMode = 0    // 0=Binaural
    private var wallMat = 2
    private var floorMat = 3
    private var ceilMat = 2
    private var ceilShape = 0
    private var activePresetIdx = 2
    private var qualityMode = 0 // 0=ECO, 1=Ultra
    private val wallMats = IntArray(16) { 2 }
    private var selectedWall = 0
    private var openingCount = 0
    private val openingWall = IntArray(8)
    private val openingType = IntArray(8)
    private val openingCurtain = IntArray(8)
    private val openingT0 = FloatArray(8)
    private val openingT1 = FloatArray(8)
    private val openingOpen = FloatArray(8)
    private var obsCount = 0
    private val obsShape = IntArray(12)
    private val obsMat = IntArray(12)
    private val obsX = FloatArray(12)
    private val obsZ = FloatArray(12)
    private val obsRx = FloatArray(12)
    private val obsRz = FloatArray(12)
    private val obsAngle = FloatArray(12)
    private val obsCat = IntArray(12) { -1 }
    private var selectedObs = -1
    private lateinit var qualityBtn: Button
    private lateinit var selWallMatBtn: Button
    private lateinit var curtainBtn: Button
    private lateinit var openRatioBtn: Button
    private lateinit var delOpeningBtn: Button
    private lateinit var delObsBtn: Button
    private val itemBtns = mutableListOf<Button>()
    // Free-form polygon vertices normalized (0..1) inside W x D
    private val polyPts = mutableListOf(
        Pair(0f, 0f), Pair(1f, 0f), Pair(1f, 1f), Pair(0f, 1f)
    )

    private var metrics = floatArrayOf(0f, 0f, 0f, 0f, 0f, 0f)

    private val blueprintCanvas: BlueprintCanvasView
    private val controlScroll: ScrollView
    private val metricsText: TextView
    private val wallBtn: Button
    private val floorBtn: Button
    private val ceilBtn: Button
    private val shapeBtn: Button
    private val srcMonoBtn: Button
    private val srcStereoBtn: Button
    private val widthRow: LinearLayout
    private val clutterLabel: TextView
    private val clutterSeek: SeekBar
    private val wetLabel: TextView
    private val wetSeek: SeekBar
    private val widthLabel: TextView
    private val widthSeek: SeekBar
    private val presetBtns = mutableListOf<Button>()
    private val micBtns = mutableListOf<Button>()

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density + 0.5f).toInt()

    init {
        orientation = if (resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)
            HORIZONTAL else VERTICAL
        setBackgroundColor(Color.parseColor("#0B0F14"))

        blueprintCanvas = BlueprintCanvasView(context)

        controlScroll = ScrollView(context).apply {
            setBackgroundColor(Color.parseColor("#0F151D"))
            isFillViewport = false
        }
        val panel = LinearLayout(context).apply {
            orientation = VERTICAL
            setPadding(dp(8), dp(6), dp(8), dp(8))
        }

        // Live acoustic readout
        metricsText = TextView(context).apply {
            textSize = 10.5f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#7DD3FC"))
            setBackgroundColor(Color.parseColor("#111A26"))
            setPadding(dp(8), dp(5), dp(8), dp(5))
            text = "室内沙盒 · 加载中..."
        }
        panel.addView(metricsText, matchWrap(bottom = 6))

        // Presets (3 rows x 3)
        panel.addView(sectionLabel("室内预设"))
        for (r in 0..2) {
            val row = LinearLayout(context).apply { orientation = HORIZONTAL }
            for (c in 0..2) {
                val idx = r * 3 + c
                val b = compactButton(PRESETS[idx].name) {
                    applyPreset(idx)
                }
                presetBtns.add(b)
                row.addView(b, LayoutParams(0, dp(32), 1f).apply {
                    marginEnd = if (c < 2) dp(4) else 0
                    bottomMargin = dp(4)
                })
            }
            panel.addView(row)
        }

        // Test exciters
        panel.addView(sectionLabel("一键试听激发（无需连接电脑）"))
        val excRow = LinearLayout(context).apply { orientation = HORIZONTAL }
        val excNames = arrayOf("拍手", "脉冲", "噪爆", "鼓点")
        for (i in excNames.indices) {
            val b = compactButton(excNames[i], "#1D4ED8") {
                onTriggerTest(i)
            }
            excRow.addView(b, LayoutParams(0, dp(32), 1f).apply {
                marginEnd = if (i < 3) dp(4) else 0
                bottomMargin = dp(6)
            })
        }
        panel.addView(excRow)

        // Source mode
        panel.addView(sectionLabel("声源模式"))
        val srcRow = LinearLayout(context).apply { orientation = HORIZONTAL }
        srcMonoBtn = compactButton("Mono 点声源") {
            sourceMode = 0
            syncSourceButtons()
            pushAll()
        }
        srcStereoBtn = compactButton("Stereo L/R 双声源") {
            sourceMode = 1
            syncSourceButtons()
            pushAll()
        }
        srcRow.addView(srcMonoBtn, LayoutParams(0, dp(30), 1f).apply { marginEnd = dp(4); bottomMargin = dp(4) })
        srcRow.addView(srcStereoBtn, LayoutParams(0, dp(30), 1f).apply { bottomMargin = dp(4) })
        panel.addView(srcRow)

        // Stereo spacing slider
        widthLabel = sliderLabel("L/R 间距: 1.2 m")
        widthSeek = SeekBar(context).apply {
            max = 58 // 0.2 .. 6.0m
            progress = 10
            setOnSeekBarChangeListener(simpleSeek { p ->
                srcWidth = 0.2f + p * 0.1f
                widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)
                pushAll()
            })
        }
        widthRow = LinearLayout(context).apply {
            orientation = VERTICAL
            addView(widthLabel)
            addView(widthSeek)
        }
        panel.addView(widthRow)

        // Mic formats (2 rows x 3)
        panel.addView(sectionLabel("拾音制式"))
        for (r in 0..1) {
            val row = LinearLayout(context).apply { orientation = HORIZONTAL }
            for (c in 0..2) {
                val idx = r * 3 + c
                val b = compactButton(MIC_NAMES[idx]) {
                    micMode = idx
                    syncMicButtons()
                    pushAll()
                }
                micBtns.add(b)
                row.addView(b, LayoutParams(0, dp(30), 1f).apply {
                    marginEnd = if (c < 2) dp(4) else 0
                    bottomMargin = dp(4)
                })
            }
            panel.addView(row)
        }

        // Materials & ceiling shape
        panel.addView(sectionLabel("材质与顶型（点击切换）"))
        val matRow1 = LinearLayout(context).apply { orientation = HORIZONTAL }
        wallBtn = compactButton("墙: ${MAT_NAMES[wallMat]}") {}
        wallBtn.setOnClickListener {
            wallMat = (wallMat + 1) % MAT_NAMES.size
            for (i in wallMats.indices) wallMats[i] = wallMat
            wallBtn.text = "墙: ${MAT_NAMES[wallMat]}"
            pushMaterials()
            pushWallMats()
            syncCadButtons()
        }
        floorBtn = compactButton("地: ${MAT_NAMES[floorMat]}") {}
        floorBtn.setOnClickListener {
            floorMat = (floorMat + 1) % MAT_NAMES.size
            floorBtn.text = "地: ${MAT_NAMES[floorMat]}"
            pushMaterials()
        }
        matRow1.addView(wallBtn, LayoutParams(0, dp(30), 1f).apply { marginEnd = dp(4); bottomMargin = dp(4) })
        matRow1.addView(floorBtn, LayoutParams(0, dp(30), 1f).apply { bottomMargin = dp(4) })
        panel.addView(matRow1)

        val matRow2 = LinearLayout(context).apply { orientation = HORIZONTAL }
        ceilBtn = compactButton("顶: ${MAT_NAMES[ceilMat]}") {}
        ceilBtn.setOnClickListener {
            ceilMat = (ceilMat + 1) % MAT_NAMES.size
            ceilBtn.text = "顶: ${MAT_NAMES[ceilMat]}"
            pushMaterials()
        }
        shapeBtn = compactButton("形: ${CEIL_NAMES[ceilShape]}") {}
        shapeBtn.setOnClickListener {
            ceilShape = (ceilShape + 1) % CEIL_NAMES.size
            shapeBtn.text = "形: ${CEIL_NAMES[ceilShape]}"
            pushMaterials()
        }
        matRow2.addView(ceilBtn, LayoutParams(0, dp(30), 1f).apply { marginEnd = dp(4); bottomMargin = dp(6) })
        matRow2.addView(shapeBtn, LayoutParams(0, dp(30), 1f).apply { bottomMargin = dp(6) })
        panel.addView(matRow2)

        // Clutter & Wet sliders
        clutterLabel = sliderLabel("物品复杂度: 20%")
        clutterSeek = SeekBar(context).apply {
            max = 100
            progress = 20
            setOnSeekBarChangeListener(simpleSeek { p ->
                clutter = p / 100f
                clutterLabel.text = "物品复杂度: $p%"
                pushAll()
            })
        }
        panel.addView(clutterLabel)
        panel.addView(clutterSeek)

        wetLabel = sliderLabel("湿声比例: 55%")
        wetSeek = SeekBar(context).apply {
            max = 100
            progress = 55
            setOnSeekBarChangeListener(simpleSeek { p ->
                wet = p / 100f
                wetLabel.text = "湿声比例: $p%"
                pushAll()
            })
        }
        panel.addView(wetLabel)
        panel.addView(wetSeek)

        // ECO / Ultra quality toggle
        qualityBtn = compactButton("音质: ECO 省电 (<20%/轨)") {}
        qualityBtn.setOnClickListener {
            qualityMode = if (qualityMode == 0) 1 else 0
            onQualityModeChanged(qualityMode)
            syncCadButtons()
        }
        panel.addView(qualityBtn, LayoutParams(LayoutParams.MATCH_PARENT, dp(32)).apply { topMargin = dp(6); bottomMargin = dp(6) })

        // Per-wall material & CAD openings section
        panel.addView(sectionLabel("单墙材质 / 门窗开口"))
        val cadRow1 = LinearLayout(context).apply { orientation = HORIZONTAL }
        selWallMatBtn = compactButton("墙#1:石膏板") {}
        selWallMatBtn.setOnClickListener {
            val w = selectedWall.coerceIn(0, (polyPts.size - 1).coerceAtLeast(0))
            wallMats[w] = (wallMats[w] + 1) % MAT_NAMES.size
            pushWallMats()
            syncCadButtons()
        }
        val addWinBtn = compactButton("+窗") { addOpeningOnSelectedWall(0) }
        val addGlassBtn = compactButton("+玻璃门") { addOpeningOnSelectedWall(1) }
        val addDoorBtn = compactButton("+门洞") { addOpeningOnSelectedWall(2) }
        cadRow1.addView(selWallMatBtn, LayoutParams(0, dp(30), 1.4f).apply { marginEnd = dp(3) })
        cadRow1.addView(addWinBtn, LayoutParams(0, dp(30), 0.7f).apply { marginEnd = dp(3) })
        cadRow1.addView(addGlassBtn, LayoutParams(0, dp(30), 0.95f).apply { marginEnd = dp(3) })
        cadRow1.addView(addDoorBtn, LayoutParams(0, dp(30), 0.8f))
        panel.addView(cadRow1, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT).apply { bottomMargin = dp(4) })

        val cadRow2 = LinearLayout(context).apply { orientation = HORIZONTAL }
        curtainBtn = compactButton("帘:-") { cycleSelectedOpeningCurtain() }
        openRatioBtn = compactButton("开:-") { stepSelectedOpeningRatio() }
        delOpeningBtn = compactButton("删开口") { deleteOpeningOnSelectedWall() }
        delObsBtn = compactButton("删家具") { deleteSelectedObstacle() }
        cadRow2.addView(curtainBtn, LayoutParams(0, dp(28), 1f).apply { marginEnd = dp(3) })
        cadRow2.addView(openRatioBtn, LayoutParams(0, dp(28), 1f).apply { marginEnd = dp(3) })
        cadRow2.addView(delOpeningBtn, LayoutParams(0, dp(28), 1f).apply { marginEnd = dp(3) })
        cadRow2.addView(delObsBtn, LayoutParams(0, dp(28), 1f))
        panel.addView(cadRow2, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT).apply { bottomMargin = dp(6) })

        // Scene-aware physical furniture/fixture palette (3x4 grid)
        panel.addView(sectionLabel("场景家具 / 设施 (物理尺寸+吸附)"))
        for (r in 0 until 3) {
            val row = LinearLayout(context).apply { orientation = HORIZONTAL }
            for (c in 0 until 4) {
                val idx = r * 4 + c
                val b = compactButton(ITEM_CATALOG[idx].name) { addCatalogItem(idx) }
                itemBtns.add(b)
                row.addView(b, LayoutParams(0, dp(28), 1f).apply { if (c < 3) marginEnd = dp(3); bottomMargin = dp(3) })
            }
            panel.addView(row)
        }

        controlScroll.addView(panel)
        addView(blueprintCanvas)
        addView(controlScroll)
        applyOrientationLayout(resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)

        syncSourceButtons()
        syncMicButtons()
        applyPreset(2) // default: 客厅
    }

    fun applyOrientationLayout(isLandscape: Boolean) {
        if (isLandscape) {
            orientation = HORIZONTAL
            blueprintCanvas.layoutParams = LayoutParams(0, LayoutParams.MATCH_PARENT, 1.45f)
            controlScroll.layoutParams = LayoutParams(0, LayoutParams.MATCH_PARENT, 1.0f)
        } else {
            orientation = VERTICAL
            blueprintCanvas.layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, 0, 1.15f)
            controlScroll.layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, 0, 1.0f)
        }
        blueprintCanvas.invalidate()
    }

    fun pushStateToNative() {
        for (i in wallMats.indices) wallMats[i] = wallMat
        openingCount = 0
        obsCount = 0
        selectedObs = -1
        selectedWall = 0
        pushMaterials()
        pushWallMats()
        pushOpenings()
        pushObstacles()
        syncCadButtons()
        pushAll()
    }

    private fun pushWallMats() {
        onWallMaterialsChanged(wallMats.copyOf())
        blueprintCanvas.invalidate()
    }

    private fun pushOpenings() {
        onOpeningsChanged(openingCount, openingWall.copyOf(), openingType.copyOf(), openingCurtain.copyOf(),
            openingT0.copyOf(), openingT1.copyOf(), openingOpen.copyOf())
        blueprintCanvas.invalidate()
    }

    private fun pushObstacles() {
        onObstaclesChanged(obsCount, obsShape.copyOf(), obsMat.copyOf(),
            obsX.copyOf(), obsZ.copyOf(), obsRx.copyOf(), obsRz.copyOf(), obsAngle.copyOf())
        blueprintCanvas.invalidate()
    }

    private fun findOpeningOnWall(w: Int): Int {
        for (i in 0 until openingCount) if (openingWall[i] == w) return i
        return -1
    }

    private fun addOpeningOnSelectedWall(type: Int) {
        val w = selectedWall.coerceIn(0, (polyPts.size - 1).coerceAtLeast(0))
        var idx = findOpeningOnWall(w)
        if (idx < 0) {
            if (openingCount >= 8) return
            idx = openingCount++
        }
        openingWall[idx] = w
        openingType[idx] = type
        openingCurtain[idx] = 0
        openingT0[idx] = 0.30f
        openingT1[idx] = if (type == 0) 0.68f else 0.72f
        openingOpen[idx] = if (type == 2) 1.0f else 0.0f
        pushOpenings()
        syncCadButtons()
    }

    private fun cycleSelectedOpeningCurtain() {
        val idx = findOpeningOnWall(selectedWall)
        if (idx < 0) return
        openingCurtain[idx] = (openingCurtain[idx] + 1) % 3
        pushOpenings()
        syncCadButtons()
    }

    private fun stepSelectedOpeningRatio() {
        val idx = findOpeningOnWall(selectedWall)
        if (idx < 0) return
        var r = openingOpen[idx] + 0.25f
        if (r > 1.01f) r = 0.0f
        openingOpen[idx] = r
        pushOpenings()
        syncCadButtons()
    }

    private fun deleteOpeningOnSelectedWall() {
        val idx = findOpeningOnWall(selectedWall)
        if (idx < 0) return
        for (i in idx until openingCount - 1) {
            openingWall[i] = openingWall[i + 1]
            openingType[i] = openingType[i + 1]
            openingCurtain[i] = openingCurtain[i + 1]
            openingT0[i] = openingT0[i + 1]
            openingT1[i] = openingT1[i + 1]
            openingOpen[i] = openingOpen[i + 1]
        }
        openingCount--
        pushOpenings()
        syncCadButtons()
    }

    private fun snapObsToWallIfNeeded(idx: Int, forceWallMount: Boolean, allowWallSnap: Boolean) {
        if (idx !in 0 until obsCount || polyPts.size < 3) return
        val ox = obsX[idx]; val oz = obsZ[idx]
        var bestD = 1e9f; var bestTx = ox; var bestTz = oz; var bestNx = 0f; var bestNz = 1f; var bestAng = 0f
        val n = polyPts.size
        for (i in 0 until n) {
            val j = (i + 1) % n
            val ax = polyPts[i].first * roomW; val az = polyPts[i].second * roomD
            val bx = polyPts[j].first * roomW; val bz = polyPts[j].second * roomD
            val ex = bx - ax; val ez = bz - az
            val l2 = ex * ex + ez * ez
            if (l2 < 1e-4f) continue
            val t = (((ox - ax) * ex + (oz - az) * ez) / l2).coerceIn(0f, 1f)
            val px = ax + ex * t; val pz = az + ez * t
            val d = hypot(ox - px, oz - pz)
            if (d < bestD) {
                bestD = d; bestTx = px; bestTz = pz
                val el = kotlin.math.sqrt(l2)
                var nx = -(bz - az) / el; var nz = (bx - ax) / el
                if ((roomW * 0.5f - px) * nx + (roomD * 0.5f - pz) * nz < 0f) { nx = -nx; nz = -nz }
                bestNx = nx; bestNz = nz
                bestAng = kotlin.math.atan2(ez, ex)
            }
        }
        if (forceWallMount || (allowWallSnap && bestD < 0.55f)) {
            val pad = obsRz[idx] + 0.02f
            obsX[idx] = bestTx + bestNx * pad
            obsZ[idx] = bestTz + bestNz * pad
            obsAngle[idx] = bestAng
        }
    }

    private fun separateSolidObstacle(idx: Int) {
        if (idx !in 0 until obsCount || (obsMat[idx] and 0x80) != 0) return
        val r1 = max(obsRx[idx], obsRz[idx]) * 0.72f
        repeat(4) {
            for (j in 0 until obsCount) {
                if (j == idx || (obsMat[j] and 0x80) != 0) continue
                val r2 = max(obsRx[j], obsRz[j]) * 0.72f
                val dx = obsX[idx] - obsX[j]; val dz = obsZ[idx] - obsZ[j]
                val d = hypot(dx, dz)
                val minD = r1 + r2 + 0.06f
                if (d < minD) {
                    val nx = if (d > 1e-4f) dx / d else 1f
                    val nz = if (d > 1e-4f) dz / d else 0f
                    obsX[idx] += nx * (minD - d + 0.02f)
                    obsZ[idx] += nz * (minD - d + 0.02f)
                }
            }
        }
        obsX[idx] = obsX[idx].coerceIn(0.2f, (roomW - 0.2f).coerceAtLeast(0.2f))
        obsZ[idx] = obsZ[idx].coerceIn(0.2f, (roomD - 0.2f).coerceAtLeast(0.2f))
    }

    private fun addCatalogItem(catIdx: Int) {
        if (catIdx !in ITEM_CATALOG.indices || obsCount >= 12) return
        val def = ITEM_CATALOG[catIdx]
        if ((def.sceneMask and (1 shl activePresetIdx.coerceIn(0, 8))) == 0) return
        val roomArea = max(1f, roomW * roomD)
        var rx = def.defRx.coerceIn(def.minRx, def.maxRx)
        var rz = def.defRz.coerceIn(def.minRz, def.maxRz)
        if (catIdx == 10) {
            val roomSpan = max(roomW, roomD)
            val pr = max(def.defRx, roomSpan * 0.032f).coerceIn(def.minRx, def.maxRx)
            rx = pr; rz = pr
        }
        val itemArea = if (def.shape == 0) (Math.PI.toFloat() * rx * rx) else (4f * rx * rz)
        if (!def.isCeil && itemArea > roomArea * 0.30f) {
            val s = kotlin.math.sqrt((roomArea * 0.28f) / max(0.01f, itemArea))
            rx = max(def.minRx, rx * s)
            rz = max(def.minRz, rz * s)
        }
        val idx = obsCount++
        obsShape[idx] = def.shape
        obsMat[idx] = (def.mat and 0x0F) or (if (def.hasClutter) 0x40 else 0) or (if (def.isCeil) 0x80 else 0)
        obsX[idx] = (roomW * 0.5f + ((idx % 3) - 1) * 0.65f).coerceIn(0.3f, (roomW - 0.3f).coerceAtLeast(0.3f))
        obsZ[idx] = if (def.wallMount) 0.35f else (roomD * 0.5f + (((idx / 3) % 3) - 1) * 0.65f).coerceIn(0.3f, (roomD - 0.3f).coerceAtLeast(0.3f))
        obsRx[idx] = rx
        obsRz[idx] = rz
        obsAngle[idx] = 0f
        obsCat[idx] = catIdx
        if (def.wallMount || def.wallSnap) snapObsToWallIfNeeded(idx, def.wallMount, def.wallSnap)
        separateSolidObstacle(idx)
        selectedObs = idx
        pushObstacles()
        syncCadButtons()
    }

    private fun deleteSelectedObstacle() {
        if (selectedObs !in 0 until obsCount) return
        for (i in selectedObs until obsCount - 1) {
            obsShape[i] = obsShape[i + 1]
            obsMat[i] = obsMat[i + 1]
            obsX[i] = obsX[i + 1]
            obsZ[i] = obsZ[i + 1]
            obsRx[i] = obsRx[i + 1]
            obsRz[i] = obsRz[i + 1]
            obsAngle[i] = obsAngle[i + 1]
            obsCat[i] = obsCat[i + 1]
        }
        obsCount--
        selectedObs = if (obsCount > 0) min(selectedObs, obsCount - 1) else -1
        pushObstacles()
        syncCadButtons()
    }

    private fun syncCadButtons() {
        if (!::qualityBtn.isInitialized) return
        qualityBtn.text = if (qualityMode == 1) "音质: 满血 Ultra (16ch+模态)" else "音质: ECO 省电 (<20%/轨)"
        qualityBtn.setBackgroundColor(Color.parseColor(if (qualityMode == 1) "#0284C7" else "#1E293B"))
        val sw = selectedWall.coerceIn(0, (polyPts.size - 1).coerceAtLeast(0))
        selWallMatBtn.text = "墙#${sw + 1}:${MAT_NAMES[wallMats[sw].coerceIn(0, MAT_NAMES.size - 1)]}"
        val opIdx = findOpeningOnWall(sw)
        val cNames = arrayOf("无", "半", "全")
        curtainBtn.text = if (opIdx >= 0) "帘:${cNames[openingCurtain[opIdx].coerceIn(0, 2)]}" else "帘:-"
        openRatioBtn.text = if (opIdx >= 0) "开:${(openingOpen[opIdx] * 100f).toInt()}%" else "开:-"
        curtainBtn.isEnabled = opIdx >= 0
        openRatioBtn.isEnabled = opIdx >= 0
        delOpeningBtn.isEnabled = opIdx >= 0
        delObsBtn.isEnabled = selectedObs in 0 until obsCount
        val presetBit = 1 shl activePresetIdx.coerceIn(0, 8)
        itemBtns.forEachIndexed { i, b ->
            val ok = (ITEM_CATALOG[i].sceneMask and presetBit) != 0 && obsCount < 12
            b.isEnabled = ok
            b.alpha = if (ok) 1f else 0.35f
        }
    }

    private fun pushPolygon() {
        val xs = FloatArray(polyPts.size) { polyPts[it].first }
        val zs = FloatArray(polyPts.size) { polyPts[it].second }
        onPolygonChanged(xs, zs)
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    fun pushAudioEnergy(envL: Float, envR: Float) {
        blueprintCanvas.pushAudioEnergy(envL, envR)
    }

    fun applyRemoteParams(arr: FloatArray) {
        if (arr.size < 21) return
        roomW = arr[1].coerceIn(2.0f, 80.0f)
        roomD = arr[2].coerceIn(2.0f, 80.0f)
        roomH = arr[3].coerceIn(2.0f, 18.0f)
        srcX = arr[4].coerceIn(0.25f, roomW - 0.25f)
        srcZ = arr[5].coerceIn(0.25f, roomD - 0.25f)
        srcY = arr[6].coerceIn(0.3f, roomH - 0.25f)
        srcWidth = arr[7].coerceIn(0.2f, 6.0f)
        micX = arr[8].coerceIn(0.25f, roomW - 0.25f)
        micZ = arr[9].coerceIn(0.25f, roomD - 0.25f)
        micY = arr[10].coerceIn(0.3f, roomH - 0.25f)
        micYaw = arr[11]
        clutter = arr[12].coerceIn(0f, 1f)
        wet = arr[13].coerceIn(0f, 1f)
        dry = arr[14].coerceIn(0f, 1f)
        sourceMode = arr[15].toInt().coerceIn(0, 1)
        micMode = arr[16].toInt().coerceIn(0, 5)
        wallMat = arr[17].toInt().coerceIn(0, MAT_NAMES.size - 1)
        floorMat = arr[18].toInt().coerceIn(0, MAT_NAMES.size - 1)
        ceilMat = arr[19].toInt().coerceIn(0, MAT_NAMES.size - 1)
        ceilShape = arr[20].toInt().coerceIn(0, CEIL_NAMES.size - 1)
        if (arr.size >= 54) {
            val pc = arr[21].toInt()
            if (pc in 3..16) {
                blueprintCanvas.invalidateClutter()
                polyPts.clear()
                for (i in 0 until pc) {
                    polyPts.add(Pair(arr[22 + i].coerceIn(-0.45f, 1.45f), arr[38 + i].coerceIn(-0.45f, 1.45f)))
                }
            }
        }
        if (arr.size >= 55) {
            srcYaw = arr[54]
        }
        wallBtn.text = "墙: ${MAT_NAMES[wallMat]}"
        floorBtn.text = "地: ${MAT_NAMES[floorMat]}"
        ceilBtn.text = "顶: ${MAT_NAMES[ceilMat]}"
        shapeBtn.text = "形: ${CEIL_NAMES[ceilShape]}"
        clutterSeek.progress = (clutter * 100f).toInt()
        wetSeek.progress = (wet * 100f).toInt()
        widthSeek.progress = ((srcWidth - 0.2f) * 10f).toInt().coerceIn(0, 58)
        clutterLabel.text = "物品复杂度: ${(clutter * 100f).toInt()}%"
        wetLabel.text = "湿声比例: ${(wet * 100f).toInt()}%"
        widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)
        syncSourceButtons()
        syncMicButtons()
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    private fun applyPreset(idx: Int) {
        activePresetIdx = idx
        blueprintCanvas.reseedClutter()
        val pr = PRESETS[idx]
        roomW = pr.w
        roomD = pr.d
        roomH = pr.h
        srcX = roomW * 0.5f
        srcZ = roomD * 0.28f
        srcY = min(1.5f, roomH - 0.5f)
        micX = roomW * 0.5f
        micZ = roomD * 0.72f
        micY = min(1.5f, roomH - 0.5f)
        srcWidth = min(1.4f, roomW * 0.42f).coerceAtLeast(0.4f)
        wallMat = pr.wallMat
        floorMat = pr.floorMat
        ceilMat = pr.ceilMat
        ceilShape = pr.ceilShape
        clutter = pr.clutter
        wet = pr.wet

        wallBtn.text = "墙: ${MAT_NAMES[wallMat]}"
        floorBtn.text = "地: ${MAT_NAMES[floorMat]}"
        ceilBtn.text = "顶: ${MAT_NAMES[ceilMat]}"
        shapeBtn.text = "形: ${CEIL_NAMES[ceilShape]}"
        clutterSeek.progress = (clutter * 100f).toInt()
        wetSeek.progress = (wet * 100f).toInt()
        widthSeek.progress = ((srcWidth - 0.2f) * 10f).toInt().coerceIn(0, 58)
        clutterLabel.text = "物品复杂度: ${(clutter * 100f).toInt()}%"
        wetLabel.text = "湿声比例: ${(wet * 100f).toInt()}%"
        widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)

        presetBtns.forEachIndexed { i, b ->
            b.setBackgroundColor(Color.parseColor(if (i == idx) "#0284C7" else "#1E293B"))
            b.setTextColor(if (i == idx) Color.WHITE else Color.parseColor("#CBD5E1"))
        }
        pushMaterials()
        pushAll()
    }

    private fun syncSourceButtons() {
        srcMonoBtn.setBackgroundColor(Color.parseColor(if (sourceMode == 0) "#0284C7" else "#1E293B"))
        srcStereoBtn.setBackgroundColor(Color.parseColor(if (sourceMode == 1) "#0284C7" else "#1E293B"))
        widthRow.visibility = if (sourceMode == 1) View.VISIBLE else View.GONE
    }

    private fun syncMicButtons() {
        micBtns.forEachIndexed { i, b ->
            b.setBackgroundColor(Color.parseColor(if (i == micMode) "#0284C7" else "#1E293B"))
            b.setTextColor(if (i == micMode) Color.WHITE else Color.parseColor("#CBD5E1"))
        }
    }

    private fun pushMaterials() {
        onMaterialsChanged(wallMat, floorMat, ceilMat, ceilShape)
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    private fun pushAll() {
        val arr = floatArrayOf(
            roomW, roomD, roomH,
            srcX, srcZ, srcY, srcWidth,
            micX, micZ, micY, micYaw,
            clutter, wet, dry,
            sourceMode.toFloat(), micMode.toFloat(), srcYaw
        )
        onParamsChanged(arr)
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    private fun refreshMetrics() {
        val m = onRequestMetrics()
        if (m != null && m.size >= 6) {
            metrics = m
            metricsText.text = String.format(
                Locale.US,
                "%.1f×%.1f×%.1fm | %.0fm³ | RT60 %.2f/%.2fs | 首反 %.1fms | 自由程 %.2fm",
                roomW, roomD, roomH, m[0], m[1], m[2], m[4], m[5]
            )
        }
    }

    private fun sectionLabel(t: String): TextView = TextView(context).apply {
        text = t
        textSize = 10f
        setTextColor(Color.parseColor("#64748B"))
        setPadding(0, dp(3), 0, dp(2))
    }

    private fun sliderLabel(t: String): TextView = TextView(context).apply {
        text = t
        textSize = 10.5f
        typeface = Typeface.MONOSPACE
        setTextColor(Color.parseColor("#94A3B8"))
        setPadding(0, dp(2), 0, 0)
    }

    private fun compactButton(label: String, bgHex: String = "#1E293B", onClick: () -> Unit): Button =
        Button(context).apply {
            text = label
            textSize = 10.5f
            isAllCaps = false
            setTextColor(Color.parseColor("#E2E8F0"))
            setBackgroundColor(Color.parseColor(bgHex))
            setPadding(dp(4), 0, dp(4), 0)
            minimumHeight = 0
            minHeight = 0
            minimumWidth = 0
            minWidth = 0
            setOnClickListener { onClick() }
        }

    private fun matchWrap(bottom: Int = 0) = LayoutParams(
        LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT
    ).apply { bottomMargin = dp(bottom) }

    private fun simpleSeek(onChange: (Int) -> Unit) = object : SeekBar.OnSeekBarChangeListener {
        override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
            if (fromUser) onChange(progress)
        }
        override fun onStartTrackingTouch(seekBar: SeekBar?) {}
        override fun onStopTrackingTouch(seekBar: SeekBar?) {}
    }

    // --- Interactive 2D Top-Down Blueprint + Bottom-Left Mini Z Cross-Section ---
    private inner class BlueprintCanvasView(ctx: Context) : View(ctx) {
        private val bgPaint = Paint().apply { color = Color.parseColor("#0B0F14") }
        private val gridPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#132030")
            strokeWidth = 1f
        }
        private val roomFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.parseColor("#102133")
        }
        private val roomStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            color = Color.parseColor("#38BDF8")
            strokeWidth = 3f
        }
        private val rayPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            color = Color.parseColor("#6638BDF8")
            strokeWidth = 1.6f
            pathEffect = DashPathEffect(floatArrayOf(8f, 6f), 0f)
        }
        private val directPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            color = Color.parseColor("#AAE2E8F0")
            strokeWidth = 1.8f
        }
        private val srcPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#F59E0B")
        }
        private val srcRPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FB7185")
        }
        private val micPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#10B981")
        }
        private val handlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#38BDF8")
        }
        private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#E2E8F0")
            textSize = 26f
            typeface = Typeface.MONOSPACE
        }
        private val tinyPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#94A3B8")
            textSize = 21f
            typeface = Typeface.MONOSPACE
        }
        private val profilePath = Path()

        private val roomRect = RectF()
        private var scale = 1f
        private var dragMode = 0 // 0=none, 1=src, 2=mic, 3=resizeCorner, 4=vertex, 10=zSrc, 11=zMic, 12=zRoof
        private var zViewMode = false
        private val insetRect = RectF()
        private val zRect = RectF()
        private var zBaseY = 0f
        private var zScaleX = 1f
        private var zScaleY = 1f
        private var zRoofStartY = 0f
        private var zRoofStartH = 3.0f
        private var zRoofStartScaleY = 1f
        private var dragVertexIdx = -1
        private var resizeStartX = 0f
        private var resizeStartY = 0f
        private var resizeStartW = 5.5f
        private var resizeStartD = 7.0f
        private var resizeStartScale = 40f
        private var resizeOriginX = 0f
        private var resizeOriginY = 0f
        private var resizeLocked = false
        private var stereoFixedX = 2.75f
        private var dragEdgeIdx = -1
        private var edgeStartX = 0f
        private var edgeStartZ = 0f
        private var edgeNx = 0f
        private var edgeNz = 1f
        private var edgeDeltaM = 0f
        private var edgeOrigPts: List<Pair<Float, Float>> = emptyList()
        private var lastTapMs = 0L
        private val pulses = mutableListOf<RayPulse>()
        private var prevIL = 0f
        private var prevIR = 0f
        private var coolL = 0
        private var coolR = 0
        private val rayTailPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeCap = Paint.Cap.ROUND
        }
        private val rayDotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
        private val rayRipplePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = 2.4f
        }

        fun pushAudioEnergy(envL: Float, envR: Float) {
            val roomSpan = max(roomW, roomD)
            val maxDist = (roomSpan * 2.35f).coerceIn(6f, 36f)
            fun toInten(peak: Float): Float {
                if (peak < 0.008f) return 0f
                val db = (20.0 * kotlin.math.log10(peak.toDouble())).toFloat()
                return ((db + 42f) / 42f).coerceIn(0.08f, 1.0f)
            }
            val iL = if (sourceMode == 1) toInten(envL) else toInten(max(envL, envR))
            val iR = if (sourceMode == 1) toInten(envR) else 0f
            var spawned = false
            if (iL > 0f && ((iL > prevIL * 1.45f + 0.14f) || coolL <= 0)) {
                if (pulses.size < 7) pulses.add(RayPulse(0f, iL, false, maxDist))
                coolL = if (iL > 0.65f) 9 else 13
                spawned = true
            }
            if (iR > 0f && ((iR > prevIR * 1.45f + 0.14f) || coolR <= 0)) {
                if (pulses.size < 7) pulses.add(RayPulse(0f, iR, true, maxDist))
                coolR = if (iR > 0.65f) 9 else 13
                spawned = true
            }
            prevIL = iL; prevIR = iR
            if (coolL > 0) coolL--
            if (coolR > 0) coolR--
            if (spawned && isAttachedToWindow && visibility == View.VISIBLE) {
                removeCallbacks(animTick)
                post(animTick)
            }
        }

        private val animTick = object : Runnable {
            override fun run() {
                if (isAttachedToWindow && visibility == View.VISIBLE && pulses.isNotEmpty()) {
                    val step = 0.28f
                    val it = pulses.iterator()
                    while (it.hasNext()) {
                        val pl = it.next()
                        pl.dist += step
                        if (pl.dist > pl.maxDist * 1.15f) it.remove()
                    }
                    invalidate()
                    if (pulses.isNotEmpty()) postDelayed(this, 33L)
                }
            }
        }

        override fun onAttachedToWindow() {
            super.onAttachedToWindow()
            removeCallbacks(animTick)
            post(animTick)
        }

        override fun onDetachedFromWindow() {
            removeCallbacks(animTick)
            super.onDetachedFromWindow()
        }

        override fun onVisibilityChanged(changedView: View, visibility: Int) {
            super.onVisibilityChanged(changedView, visibility)
            removeCallbacks(animTick)
            if (visibility == View.VISIBLE && isAttachedToWindow) post(animTick)
        }
        private var lastTapX = 0f
        private var lastTapY = 0f
        private val roomPolyPath = Path()
        private val vertexPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#38BDF8") }

        private fun computeTransform(w: Float, h: Float) {
            if (resizeLocked) {
                scale = resizeStartScale
                roomRect.set(resizeOriginX, resizeOriginY, resizeOriginX + roomW * scale, resizeOriginY + roomD * scale)
                return
            }
            val padL = w * 0.08f
            val padR = w * 0.08f
            val padT = h * 0.14f
            val padB = h * 0.24f
            val availW = max(60f, w - padL - padR)
            val availH = max(60f, h - padT - padB)
            scale = min(availW / roomW, availH / roomD)
            val rw = roomW * scale
            val rd = roomD * scale
            val left = padL + (availW - rw) * 0.5f
            val top = padT + (availH - rd) * 0.5f
            roomRect.set(left, top, left + rw, top + rd)
        }

        private fun wx(x: Float): Float = roomRect.left + x * scale
        private fun wz(z: Float): Float = roomRect.top + z * scale

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val w = width.toFloat()
            val h = height.toFloat()
            canvas.drawRect(0f, 0f, w, h, bgPaint)

            // Engineering grid
            val step = max(28f, min(w, h) / 14f)
            var gx = 0f
            while (gx < w) { canvas.drawLine(gx, 0f, gx, h, gridPaint); gx += step }
            var gy = 0f
            while (gy < h) { canvas.drawLine(0f, gy, w, gy, gridPaint); gy += step }

            val insetW = min(220f, w * 0.36f)
            insetRect.set(18f, h - 118f, 18f + insetW, h - 20f)

            if (zViewMode) {
                drawFullElevation(canvas, w, h)
                drawMiniTopDown(canvas, insetRect.left, insetRect.top, insetRect.width(), insetRect.height())
                return
            }

            computeTransform(w, h)

            // Subtle interior tint by wall material
            val tint = when (wallMat) {
                0 -> "#102838" // tile
                1 -> "#161E29" // concrete
                2 -> "#132234" // plaster
                3 -> "#241B14" // wood
                4 -> "#14241E" // foam
                else -> "#211926" // carpet
            }
            roomFill.color = Color.parseColor(tint)
            roomPolyPath.reset()
            if (polyPts.size >= 3) {
                polyPts.forEachIndexed { i, pt ->
                    val px = roomRect.left + pt.first * roomRect.width()
                    val pz = roomRect.top + pt.second * roomRect.height()
                    if (i == 0) roomPolyPath.moveTo(px, pz) else roomPolyPath.lineTo(px, pz)
                }
                roomPolyPath.close()
                canvas.drawPath(roomPolyPath, roomFill)
            } else {
                canvas.drawRect(roomRect, roomFill)
            }

            // Randomized organic clutter obstacles (also act as real ray scatterers!)
            rebuildClutterIfNeeded()
            val cFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#4D475569"); style = Paint.Style.FILL }
            val cStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#6694A3B8"); style = Paint.Style.STROKE; strokeWidth = 2f }
            for (ob in clutterItems) {
                val ox = wx(ob.x * roomW)
                val oz = wz(ob.z * roomD)
                val rr = max(7f, ob.rM * scale)
                canvas.drawCircle(ox, oz, rr, cFill)
                canvas.drawCircle(ox, oz, rr, cStroke)
            }

            if (polyPts.size >= 3) {
                val edgeP = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND }
                for (i in polyPts.indices) {
                    val j = (i + 1) % polyPts.size
                    val ax = roomRect.left + polyPts[i].first * roomRect.width()
                    val az = roomRect.top + polyPts[i].second * roomRect.height()
                    val bx = roomRect.left + polyPts[j].first * roomRect.width()
                    val bz = roomRect.top + polyPts[j].second * roomRect.height()
                    val isSel = (i == selectedWall)
                    edgeP.color = if (isSel) Color.parseColor("#FDE047") else MAT_COLORS[wallMats[i].coerceIn(0, MAT_COLORS.size - 1)]
                    edgeP.strokeWidth = if (isSel) 8f else 5f
                    canvas.drawLine(ax, az, bx, bz, edgeP)
                }
                // CAD openings on walls
                for (oi in 0 until openingCount) {
                    val wi = openingWall[oi]
                    if (wi !in polyPts.indices) continue
                    val wj = (wi + 1) % polyPts.size
                    val ax = roomRect.left + polyPts[wi].first * roomRect.width()
                    val az = roomRect.top + polyPts[wi].second * roomRect.height()
                    val bx = roomRect.left + polyPts[wj].first * roomRect.width()
                    val bz = roomRect.top + polyPts[wj].second * roomRect.height()
                    val x0 = ax + (bx - ax) * openingT0[oi]; val z0 = az + (bz - az) * openingT0[oi]
                    val x1 = ax + (bx - ax) * openingT1[oi]; val z1 = az + (bz - az) * openingT1[oi]
                    val el = hypot(bx - ax, bz - az)
                    val nx = if (el > 1f) -(bz - az) / el else 0f
                    val nz = if (el > 1f) (bx - ax) / el else 1f
                    edgeP.color = Color.parseColor("#0B0F14"); edgeP.strokeWidth = 10f
                    canvas.drawLine(x0, z0, x1, z1, edgeP)
                    if (openingType[oi] == 0 || openingType[oi] == 1) {
                        val mx = x0 + (x1 - x0) * (1f - openingOpen[oi])
                        val mz = z0 + (z1 - z0) * (1f - openingOpen[oi])
                        edgeP.color = Color.parseColor(if (openingType[oi] == 0) "#38BDF8" else "#2DD4BF")
                        edgeP.strokeWidth = 3f
                        canvas.drawLine(x0 + nx * 3f, z0 + nz * 3f, mx + nx * 3f, mz + nz * 3f, edgeP)
                        canvas.drawLine(x0 - nx * 3f, z0 - nz * 3f, mx - nx * 3f, mz - nz * 3f, edgeP)
                    }
                    if (openingCurtain[oi] > 0) {
                        val cFrac = if (openingCurtain[oi] == 1) 0.5f else 1f
                        edgeP.color = Color.parseColor("#C084FC"); edgeP.strokeWidth = 3.5f
                        canvas.drawLine(x0 + nx * 8f, z0 + nz * 8f,
                            x0 + (x1 - x0) * cFrac + nx * 8f, z0 + (z1 - z0) * cFrac + nz * 8f, edgeP)
                    }
                }
                // Custom physical furniture / obstacles
                val obsFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
                val obsStr = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
                for (oi in 0 until obsCount) {
                    val isCeil = (obsMat[oi] and 0x80) != 0
                    val isSel = (oi == selectedObs)
                    val cx = wx(obsX[oi]); val cz = wz(obsZ[oi])
                    val hw = obsRx[oi] * scale; val hd = obsRz[oi] * scale
                    val baseCol = MAT_COLORS[(obsMat[oi] and 0x0F).coerceIn(0, MAT_COLORS.size - 1)]
                    obsFill.color = ((if (isCeil) 0x33 else 0x77) shl 24) or (baseCol and 0x00FFFFFF)
                    obsStr.color = if (isSel) Color.parseColor("#FDE047") else baseCol
                    obsStr.strokeWidth = if (isSel) 4f else 2.2f
                    canvas.save()
                    canvas.rotate(Math.toDegrees(obsAngle[oi].toDouble()).toFloat(), cx, cz)
                    if (obsShape[oi] == 0) {
                        canvas.drawOval(RectF(cx - hw, cz - hd, cx + hw, cz + hd), obsFill)
                        canvas.drawOval(RectF(cx - hw, cz - hd, cx + hw, cz + hd), obsStr)
                    } else {
                        canvas.drawRect(cx - hw, cz - hd, cx + hw, cz + hd, obsFill)
                        canvas.drawRect(cx - hw, cz - hd, cx + hw, cz + hd, obsStr)
                    }
                    if (isSel) {
                        val ci = obsCat[oi]
                        val isWm = ci in ITEM_CATALOG.indices && ITEM_CATALOG[ci].wallMount
                        if (!isWm) {
                            val hOff = max(hw, hd) + 34f
                            obsStr.color = Color.parseColor("#38BDF8")
                            obsStr.strokeWidth = 3f
                            canvas.drawLine(cx, cz, cx + hOff, cz, obsStr)
                            obsFill.color = Color.parseColor("#0B1220")
                            canvas.drawCircle(cx + hOff, cz, 12f, obsFill)
                            canvas.drawCircle(cx + hOff, cz, 12f, obsStr)
                        }
                    }
                    canvas.restore()
                }
                polyPts.forEach { pt ->
                    val px = roomRect.left + pt.first * roomRect.width()
                    val pz = roomRect.top + pt.second * roomRect.height()
                    canvas.drawCircle(px, pz, 9f, vertexPaint)
                }
            } else {
                canvas.drawRect(roomRect, roomStroke)
            }

            // 1st-order reflection rays from emitter(s) to mic
            val mx = wx(micX)
            val mz = wz(micZ)
            val emitters = if (sourceMode == 1) {
                val hw = srcWidth * 0.5f
                listOf(
                    Triple((srcX - hw).coerceIn(0.2f, roomW - 0.2f), srcZ, "L"),
                    Triple((srcX + hw).coerceIn(0.2f, roomW - 0.2f), srcZ, "R")
                )
            } else {
                listOf(Triple(srcX, srcZ, "S"))
            }

            // Draw rays UNDERNEATH source/mic pins so S/L/R/M are always crystal clear on top
            drawAnimatedRays(canvas, emitters)

            for ((ex, ez, tag) in emitters) {
                val sx = wx(ex)
                val sz = wz(ez)
                // Direct path (subtle guide line; dashed reflection guides removed)
                directPaint.alpha = 85
                canvas.drawLine(sx, sz, mx, mz, directPaint)
                // Source directional emission fan + rotation handle
                val sBaseAng = kotlin.math.atan2(kotlin.math.cos(srcYaw), kotlin.math.sin(srcYaw))
                val sColRgb = if (tag == "R") 0xFB7185 else 0xF59E0B
                drawSector(canvas, sx, sz, sBaseAng, Math.toRadians(52.0).toFloat(), 84f, sColRgb, 0.24f)
                if (tag != "R") {
                    val shx = sx + kotlin.math.cos(sBaseAng) * 84f
                    val shz = sz + kotlin.math.sin(sBaseAng) * 84f
                    rayDotPaint.color = Color.parseColor("#F59E0B")
                    canvas.drawCircle(shx, shz, 11f, rayDotPaint)
                    rayDotPaint.color = Color.parseColor("#0B0F14")
                    canvas.drawCircle(shx, shz, 4.5f, rayDotPaint)
                }
                // Source pin
                val p = if (tag == "R") srcRPaint else srcPaint
                canvas.drawCircle(sx, sz, 18f, p)
                labelPaint.textAlign = Paint.Align.CENTER
                labelPaint.textSize = 22f
                labelPaint.color = Color.parseColor("#0B0F14")
                canvas.drawText(tag, sx, sz + 8f, labelPaint)
            }

            // Mic pickup pattern sectors (accurate per micMode) + rotation handle
            drawMicPattern(canvas, mx, mz, micYaw, micMode)

            // Mic pin
            canvas.drawCircle(mx, mz, 20f, micPaint)
            labelPaint.textAlign = Paint.Align.CENTER
            labelPaint.textSize = 22f
            labelPaint.color = Color.parseColor("#0B0F14")
            canvas.drawText("M", mx, mz + 8f, labelPaint)

            // Resize handle at bottom-right corner (diagonal grip + live WxD badge while dragging)
            val rx = roomRect.right
            val ry = roomRect.bottom
            val gripBg = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = if (dragMode == 3) Color.parseColor("#7DD3FC") else Color.parseColor("#38BDF8")
                style = Paint.Style.FILL
            }
            val gripLine = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#0B0F14")
                strokeWidth = 3.2f
                strokeCap = Paint.Cap.ROUND
            }
            canvas.drawRoundRect(RectF(rx - 18f, ry - 18f, rx + 18f, ry + 18f), 8f, 8f, gripBg)
            canvas.drawLine(rx - 7f, ry + 9f, rx + 9f, ry - 7f, gripLine)
            canvas.drawLine(rx + 1f, ry + 9f, rx + 9f, ry + 1f, gripLine)
            if (dragMode == 9 && dragEdgeIdx in polyPts.indices) {
                val i0 = dragEdgeIdx
                val i1 = (dragEdgeIdx + 1) % polyPts.size
                val ax = roomRect.left + polyPts[i0].first * roomRect.width()
                val az = roomRect.top + polyPts[i0].second * roomRect.height()
                val bx = roomRect.left + polyPts[i1].first * roomRect.width()
                val bz = roomRect.top + polyPts[i1].second * roomRect.height()
                val emx = 0.5f * (ax + bx); val emz = 0.5f * (az + bz)
                val lenM = hypot((polyPts[i1].first - polyPts[i0].first) * roomW, (polyPts[i1].second - polyPts[i0].second) * roomD)
                val badge = RectF(emx - 95f, emz - 46f, emx + 95f, emz - 6f)
                val bFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#E60F172A") }
                val bStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#38BDF8"); style = Paint.Style.STROKE; strokeWidth = 2f }
                val bTxt = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#E0F2FE"); textSize = 24f; typeface = Typeface.DEFAULT_BOLD; textAlign = Paint.Align.CENTER }
                canvas.drawRoundRect(badge, 10f, 10f, bFill)
                canvas.drawRoundRect(badge, 10f, 10f, bStroke)
                val sign = if (edgeDeltaM >= 0f) "+" else ""
                canvas.drawText(String.format(Locale.US, "%s%.1fm | %.1fm", sign, edgeDeltaM, lenM), badge.centerX(), badge.centerY() + 8f, bTxt)
            }
            if (dragMode == 3) {
                val badge = RectF(rx - 150f, ry - 68f, rx - 4f, ry - 26f)
                val bFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#E60F172A") }
                val bStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                    color = Color.parseColor("#38BDF8")
                    style = Paint.Style.STROKE
                    strokeWidth = 2f
                }
                canvas.drawRoundRect(badge, 10f, 10f, bFill)
                canvas.drawRoundRect(badge, 10f, 10f, bStroke)
                val bTxt = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                    color = Color.parseColor("#E2E8F0")
                    textSize = 24f
                    textAlign = Paint.Align.CENTER
                    typeface = Typeface.DEFAULT_BOLD
                }
                canvas.drawText(String.format(Locale.US, "%.1f × %.1f m", roomW, roomD), badge.centerX(), badge.centerY() + 8f, bTxt)
            }

            // Top-left blueprint caption
            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.color = Color.parseColor("#7DD3FC")
            canvas.drawText(
                String.format(Locale.US, "2D 蓝图 %.1f×%.1fm (双击墙加点 / 双击点删点 / 拖 S·M·角)", roomW, roomD),
                18f, 32f, tinyPaint
            )
            tinyPaint.color = Color.parseColor("#94A3B8")
            val dist = hypot(srcX - micX, srcZ - micZ)
            canvas.drawText(
                String.format(Locale.US, "直达距 %.2fm · 制式 %s · 墙:%s", dist, MIC_NAMES[micMode], MAT_NAMES[wallMat]),
                18f, 58f, tinyPaint
            )

            // Bottom-left mini Z cross-section profile
            drawCrossSection(canvas, insetRect.left, insetRect.top, insetRect.width(), insetRect.height())
        }

        private val clutterItems = mutableListOf<ClutterItem>()
        private var lastClutterCount = -1
        private var lastClutterW = -1f
        private var lastClutterD = -1f
        private var clutterSeed = 0xA341316Cu.toInt()

        fun reseedClutter() { lastClutterCount = -1 }

        private fun isPointInsidePolygon(px: Float, pz: Float): Boolean {
            val n = polyPts.size
            if (n < 3) return px in 0f..1f && pz in 0f..1f
            var inside = false
            var j = n - 1
            for (i in 0 until n) {
                val xi = polyPts[i].first; val zi = polyPts[i].second
                val xj = polyPts[j].first; val zj = polyPts[j].second
                val intersect = ((zi > pz) != (zj > pz)) && (px < (xj - xi) * (pz - zi) / ((zj - zi) + 1e-6f) + xi)
                if (intersect) inside = !inside
                j = i
            }
            return inside
        }

        private fun distToPolygonEdgeMeters(nx: Float, nz: Float, W: Float, D: Float): Float {
            val n = polyPts.size
            if (n < 3) return 10f
            val px = nx * W; val pz = nz * D
            var best = 1e9f
            for (i in 0 until n) {
                val j = (i + 1) % n
                val ax = polyPts[i].first * W; val az = polyPts[i].second * D
                val bx = polyPts[j].first * W; val bz = polyPts[j].second * D
                val ex = bx - ax; val ez = bz - az
                val len2 = ex * ex + ez * ez
                val t = if (len2 > 1e-5f) (((px - ax) * ex + (pz - az) * ez) / len2).coerceIn(0f, 1f) else 0f
                val d = hypot(px - (ax + ex * t), pz - (az + ez * t))
                if (d < best) best = d
            }
            return best
        }

        fun invalidateClutter() { lastClutterCount = -1 }

        private fun rebuildClutterIfNeeded() {
            // Fixed pseudo-random clutter dots removed; only user-added customObs bounce particles.
            clutterItems.clear()
            lastClutterCount = 0
            return
            val targetCount = if (clutter > 0.04f) (clutter * 24f + 0.5f).toInt().coerceIn(1, 24) else 0
            if (targetCount == lastClutterCount && kotlin.math.abs(roomW - lastClutterW) < 0.05f && kotlin.math.abs(roomD - lastClutterD) < 0.05f) return
            lastClutterCount = targetCount
            lastClutterW = roomW
            lastClutterD = roomD
            clutterItems.clear()
            if (targetCount == 0) return

            var minX = 0f; var maxX = 1f; var minZ = 0f; var maxZ = 1f
            if (polyPts.size >= 3) {
                minX = polyPts[0].first; maxX = minX
                minZ = polyPts[0].second; maxZ = minZ
                for (pt in polyPts) {
                    if (pt.first < minX) minX = pt.first
                    if (pt.first > maxX) maxX = pt.first
                    if (pt.second < minZ) minZ = pt.second
                    if (pt.second > maxZ) maxZ = pt.second
                }
            }

            var rng = clutterSeed xor (targetCount * 2654435761u.toInt())
            fun nextF(): Float {
                rng = rng xor (rng shl 13)
                rng = rng xor (rng ushr 17)
                rng = rng xor (rng shl 5)
                return (rng and 0xFFFFFF).toFloat() / 16777216f
            }
            val minClear = 0.55f
            var tries = 0
            while (tries < targetCount * 16 && clutterItems.size < targetCount) {
                tries++
                val nx = minX + nextF() * (maxX - minX)
                val nz = minZ + nextF() * (maxZ - minZ)
                val rM = 0.16f + nextF() * 0.34f
                if (!isPointInsidePolygon(nx, nz)) continue
                if (distToPolygonEdgeMeters(nx, nz, roomW, roomD) < rM + 0.12f) continue
                val xm = nx * roomW; val zm = nz * roomD
                if (hypot(xm - srcX, zm - srcZ) < minClear + rM) continue
                if (hypot(xm - micX, zm - micZ) < minClear + rM) continue
                clutterItems.add(ClutterItem(nx, nz, rM))
            }
        }

        private fun drawSector(
            canvas: Canvas, cx: Float, cy: Float, centerAng: Float,
            halfSpread: Float, radius: Float, rgb: Int, fillAlpha: Float
        ) {
            val path = Path()
            path.moveTo(cx, cy)
            val segs = 16
            for (i in 0..segs) {
                val a = centerAng - halfSpread + 2f * halfSpread * (i.toFloat() / segs)
                path.lineTo(cx + kotlin.math.cos(a) * radius, cy + kotlin.math.sin(a) * radius)
            }
            path.close()
            val fa = (fillAlpha * 255f).toInt().coerceIn(0, 255)
            val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = (fa shl 24) or rgb
                style = Paint.Style.FILL
            }
            val sa = (min(1f, fillAlpha * 2.8f) * 255f).toInt().coerceIn(0, 255)
            val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = (sa shl 24) or rgb
                style = Paint.Style.STROKE
                strokeWidth = 2.4f
            }
            canvas.drawPath(path, fill)
            canvas.drawPath(path, stroke)
        }

        private fun drawMicPattern(canvas: Canvas, mx: Float, mz: Float, yaw: Float, mode: Int) {
            val fwd = kotlin.math.atan2(-kotlin.math.cos(yaw), -kotlin.math.sin(yaw))
            val right = fwd + (Math.PI / 2.0).toFloat()
            val colL = 0x22D3EE
            val colR = 0x10B981
            val colMid = 0x34D399
            val R = 88f

            when (mode) {
                0 -> { // Binaural: dual side ear lobes (±90°)
                    drawSector(canvas, mx, mz, fwd - (Math.PI / 2.0).toFloat(), Math.toRadians(52.0).toFloat(), R * 0.85f, colL, 0.22f)
                    drawSector(canvas, mx, mz, fwd + (Math.PI / 2.0).toFloat(), Math.toRadians(52.0).toFloat(), R * 0.85f, colR, 0.22f)
                }
                1 -> { // ORTF: spaced cardioids angled ±55°
                    val off = 14f
                    drawSector(canvas, mx - kotlin.math.cos(right) * off, mz - kotlin.math.sin(right) * off, fwd - Math.toRadians(55.0).toFloat(), Math.toRadians(48.0).toFloat(), R * 0.92f, colL, 0.22f)
                    drawSector(canvas, mx + kotlin.math.cos(right) * off, mz + kotlin.math.sin(right) * off, fwd + Math.toRadians(55.0).toFloat(), Math.toRadians(48.0).toFloat(), R * 0.92f, colR, 0.22f)
                }
                2 -> { // AB: spaced omni circles
                    val off = 24f; val orad = 46f
                    val fl = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0x2E shl 24) or colL; style = Paint.Style.FILL }
                    val sl = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0xA8 shl 24) or colL; style = Paint.Style.STROKE; strokeWidth = 2.4f }
                    val fr = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0x2E shl 24) or colR; style = Paint.Style.FILL }
                    val sr = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0xA8 shl 24) or colR; style = Paint.Style.STROKE; strokeWidth = 2.4f }
                    val lx = mx - kotlin.math.cos(right) * off; val lz = mz - kotlin.math.sin(right) * off
                    val rx = mx + kotlin.math.cos(right) * off; val rz = mz + kotlin.math.sin(right) * off
                    canvas.drawCircle(lx, lz, orad, fl); canvas.drawCircle(lx, lz, orad, sl)
                    canvas.drawCircle(rx, rz, orad, fr); canvas.drawCircle(rx, rz, orad, sr)
                }
                3 -> { // XY: crossed coincident cardioids (±45°)
                    drawSector(canvas, mx, mz, fwd - Math.toRadians(45.0).toFloat(), Math.toRadians(46.0).toFloat(), R, colL, 0.24f)
                    drawSector(canvas, mx, mz, fwd + Math.toRadians(45.0).toFloat(), Math.toRadians(46.0).toFloat(), R, colR, 0.24f)
                }
                4 -> { // MS: forward cardioid Mid + side figure-8 lobes
                    drawSector(canvas, mx, mz, fwd, Math.toRadians(52.0).toFloat(), R, colMid, 0.24f)
                    drawSector(canvas, mx, mz, fwd - (Math.PI / 2.0).toFloat(), Math.toRadians(34.0).toFloat(), R * 0.78f, colL, 0.19f)
                    drawSector(canvas, mx, mz, fwd + (Math.PI / 2.0).toFloat(), Math.toRadians(34.0).toFloat(), R * 0.78f, colR, 0.19f)
                }
                else -> { // Mono: single forward cardioid
                    drawSector(canvas, mx, mz, fwd, Math.toRadians(58.0).toFloat(), R, colMid, 0.26f)
                }
            }

            // Forward rotation handle dot
            val hx = mx + kotlin.math.cos(fwd) * R
            val hz = mz + kotlin.math.sin(fwd) * R
            rayDotPaint.color = Color.parseColor("#34D399")
            canvas.drawCircle(hx, hz, 11f, rayDotPaint)
            rayDotPaint.color = Color.parseColor("#0B0F14")
            canvas.drawCircle(hx, hz, 4.5f, rayDotPaint)
        }

        private fun lerpRgb(a: Int, b: Int, t: Float): Int {
            val k = t.coerceIn(0f, 1f)
            val ar = (a shr 16) and 0xFF; val ag = (a shr 8) and 0xFF; val ab = a and 0xFF
            val br = (b shr 16) and 0xFF; val bg = (b shr 8) and 0xFF; val bb = b and 0xFF
            val r = (ar + (br - ar) * k).toInt()
            val g = (ag + (bg - ag) * k).toInt()
            val bl = (ab + (bb - ab) * k).toInt()
            return (r shl 16) or (g shl 8) or bl
        }

        private fun drawAnimatedRays(canvas: Canvas, emitters: List<Triple<Float, Float, String>>) {
            if (pulses.isEmpty()) return
            val nPoly = polyPts.size
            if (nPoly < 3 || roomRect.width() < 20f || roomRect.height() < 20f) return
            val W = roomW
            val D = roomD
            val roomSpan = max(W, D)
            val baseTail = (roomSpan * 0.42f).coerceIn(1.2f, 5.2f)

            for (pl in pulses) {
                val emIdx = if (pl.isR && emitters.size > 1) 1 else 0
                if (emIdx >= emitters.size) continue
                val (ex0, ez0, tag) = emitters[emIdx]
                val inten = pl.intensity
                val numRays = if (inten > 0.65f) 6 else if (inten > 0.35f) 4 else 3
                val tailLen = baseTail * (0.55f + 0.65f * inten)
                val sHead = pl.dist
                val sTail = sHead - tailLen
                val paleDir = if (tag == "R") 0xFECDD3 else 0xFEF08A
                val deepDir = if (tag == "R") 0xE11D48 else 0xD97706
                val dirColor = lerpRgb(paleDir, deepDir, inten)
                val refColor = lerpRgb(0xBAE6FD, 0x0284C7, inten)
                val distFade = Math.pow((1f - (sHead / pl.maxDist)).coerceIn(0f, 1f).toDouble(), 1.65).toFloat()
                val alphaGain = (0.18f + 0.34f * inten) * distFade
                if (alphaGain < 0.02f) continue
                val maxBounces = if (inten > 0.45f) 3 else 2

                for (r in 0 until numRays) {
                    val baseAim = kotlin.math.atan2(kotlin.math.cos(srcYaw), kotlin.math.sin(srcYaw))
                    val spread = Math.toRadians(52.0).toFloat()
                    val frac = if (numRays > 1) (r.toFloat() / (numRays - 1) - 0.5f) else 0f
                    val angle = if (r % 4 == 0) baseAim + frac * (2.0 * Math.PI).toFloat()
                                else baseAim + frac * spread * 2f
                    var ox = ex0
                    var oz = ez0
                    var dx = kotlin.math.cos(angle)
                    var dz = kotlin.math.sin(angle)
                    var distSoFar = 0f

                    var bounce = 0
                    while (bounce < maxBounces && distSoFar < pl.maxDist) {
                        var bestT = 1e9f
                        var hitNx = 0f
                        var hitNz = 0f
                        for (i in 0 until nPoly) {
                            val j = (i + 1) % nPoly
                            val ax = polyPts[i].first * W
                            val az = polyPts[i].second * D
                            val bx = polyPts[j].first * W
                            val bz = polyPts[j].second * D
                            val ex = bx - ax
                            val ez = bz - az
                            val denom = dx * ez - dz * ex
                            if (kotlin.math.abs(denom) < 1e-5f) continue
                            val qx = ax - ox
                            val qz = az - oz
                            val t = (qx * ez - qz * ex) / denom
                            val u = (qx * dz - qz * dx) / denom
                            if (t > 1e-3f && t < bestT && u >= 0f && u <= 1f) {
                                bestT = t
                                val elen = hypot(ex, ez)
                                if (elen > 1e-5f) {
                                    hitNx = -ez / elen
                                    hitNz = ex / elen
                                }
                            }
                        }
                        // Check ray-circle intersections with clutter obstacles
                        var hitClutter = false
                        for (ob in clutterItems) {
                            val cx = ob.x * W
                            val cz = ob.z * D
                            val rad = ob.rM
                            val lx = ox - cx
                            val lz = oz - cz
                            val b = lx * dx + lz * dz
                            val c = lx * lx + lz * lz - rad * rad
                            val disc = b * b - c
                            if (disc <= 0f) continue
                            val t = -b - kotlin.math.sqrt(disc)
                            if (t > 1e-3f && t < bestT) {
                                bestT = t
                                val hx = ox + dx * t
                                val hz = oz + dz * t
                                val inv = 1f / max(1e-4f, hypot(hx - cx, hz - cz))
                                hitNx = (hx - cx) * inv
                                hitNz = (hz - cz) * inv
                                hitClutter = true
                            }
                        }
                        // Check ray intersections with user-added custom obstacles (circle & rotated OBB)
                        for (oi in 0 until obsCount) {
                            if ((obsMat[oi] and 0x80) != 0) continue // skip ceiling lamps
                            val cx = obsX[oi]; val cz = obsZ[oi]
                            if (obsShape[oi] == 0) {
                                val rad = max(0.08f, max(obsRx[oi], obsRz[oi]))
                                val lx = ox - cx; val lz = oz - cz
                                val b = lx * dx + lz * dz
                                val c = lx * lx + lz * lz - rad * rad
                                val disc = b * b - c
                                if (disc <= 0f) continue
                                val t = -b - kotlin.math.sqrt(disc)
                                if (t > 1e-3f && t < bestT) {
                                    bestT = t
                                    val hx = ox + dx * t; val hz = oz + dz * t
                                    val inv = 1f / max(1e-4f, hypot(hx - cx, hz - cz))
                                    hitNx = (hx - cx) * inv; hitNz = (hz - cz) * inv
                                    hitClutter = true
                                }
                            } else {
                                val ca = kotlin.math.cos(obsAngle[oi]); val sa = kotlin.math.sin(obsAngle[oi])
                                val rx = max(0.05f, obsRx[oi]); val rz = max(0.05f, obsRz[oi])
                                val relX = ox - cx; val relZ = oz - cz
                                val loX = relX * ca + relZ * sa
                                val loZ = -relX * sa + relZ * ca
                                val ldX = dx * ca + dz * sa
                                val ldZ = -dx * sa + dz * ca
                                var tMin = -1e9f; var tMax = 1e9f
                                var nLocX = 0f; var nLocZ = 0f
                                if (kotlin.math.abs(ldX) > 1e-6f) {
                                    var tx1 = (-rx - loX) / ldX; var tx2 = (rx - loX) / ldX
                                    var n1 = -1f
                                    if (tx1 > tx2) { val tmp = tx1; tx1 = tx2; tx2 = tmp; n1 = 1f }
                                    if (tx1 > tMin) { tMin = tx1; nLocX = n1; nLocZ = 0f }
                                    tMax = kotlin.math.min(tMax, tx2)
                                } else if (loX < -rx || loX > rx) continue
                                if (kotlin.math.abs(ldZ) > 1e-6f) {
                                    var tz1 = (-rz - loZ) / ldZ; var tz2 = (rz - loZ) / ldZ
                                    var n1 = -1f
                                    if (tz1 > tz2) { val tmp = tz1; tz1 = tz2; tz2 = tmp; n1 = 1f }
                                    if (tz1 > tMin) { tMin = tz1; nLocX = 0f; nLocZ = n1 }
                                    tMax = kotlin.math.min(tMax, tz2)
                                } else if (loZ < -rz || loZ > rz) continue
                                if (tMax >= tMin && tMin > 1e-3f && tMin < bestT) {
                                    bestT = tMin
                                    hitNx = nLocX * ca - nLocZ * sa
                                    hitNz = nLocX * sa + nLocZ * ca
                                    hitClutter = true
                                }
                            }
                        }
                        if (bestT > 1e8f) break

                        val nx = ox + dx * bestT
                        val nz = oz + dz * bestT
                        val d0 = distSoFar
                        val d1 = distSoFar + bestT
                        val baseRgb = if (bounce == 0) dirColor else refColor
                        val bounceAtt = when (bounce) { 0 -> 1.0f; 1 -> 0.52f; else -> 0.24f }

                        if (bounce < maxBounces - 1 && sHead >= d1 && sHead <= d1 + tailLen * 0.45f) {
                            val kk = (sHead - d1) / (tailLen * 0.45f)
                            val rad = (4f + 3.5f * inten) + kk * (12f + 12f * inten)
                            val a = ((1f - kk) * 0.50f * alphaGain * 255f).toInt().coerceIn(0, 255)
                            rayRipplePaint.color = (a shl 24) or refColor
                            rayRipplePaint.strokeWidth = 1.6f + 1.6f * inten
                            canvas.drawCircle(wx(nx), wz(nz), rad, rayRipplePaint)
                        }

                        val ov0 = max(d0, sTail)
                        val ov1 = min(d1, sHead)
                        if (ov1 > ov0 && bestT > 1e-4f) {
                            val steps = 5
                            for (st in 0 until steps) {
                                val sa = ov0 + (ov1 - ov0) * (st.toFloat() / steps)
                                val sb = ov0 + (ov1 - ov0) * ((st + 1).toFloat() / steps)
                                val fa = (sa - d0) / bestT
                                val fb = (sb - d0) / bestT
                                val life = ((sb - sTail) / tailLen).coerceIn(0f, 1f)
                                val a = (life * life * bounceAtt * 0.90f * alphaGain * 255f).toInt().coerceIn(0, 255)
                                rayTailPaint.color = (a shl 24) or baseRgb
                                rayTailPaint.strokeWidth = (1.0f + 0.8f * inten) * (0.5f + 0.5f * distFade) + life * (1.2f + 1.0f * inten)
                                canvas.drawLine(
                                    wx(ox + (nx - ox) * fa), wz(oz + (nz - oz) * fa),
                                    wx(ox + (nx - ox) * fb), wz(oz + (nz - oz) * fb),
                                    rayTailPaint
                                )
                            }
                        }

                        if (sHead >= d0 && sHead <= d1 && bestT > 1e-4f) {
                            val fh = (sHead - d0) / bestT
                            val hx = wx(ox + (nx - ox) * fh)
                            val hz = wz(oz + (nz - oz) * fh)
                            val szScale = (0.55f + 0.45f * distFade) * (0.65f + 0.35f * bounceAtt)
                            val haloR = (5.5f + 5.5f * inten) * szScale
                            val coreR = (2.2f + 2.0f * inten) * szScale
                            val ha = (0.42f * bounceAtt * alphaGain * 255f).toInt().coerceIn(0, 255)
                            rayDotPaint.color = (ha shl 24) or baseRgb
                            canvas.drawCircle(hx, hz, haloR, rayDotPaint)
                            val coreRgb = lerpRgb(baseRgb, 0xFFFFFF, 0.35f + 0.35f * (1f - inten))
                            val ca = (0.95f * bounceAtt * alphaGain * 255f).toInt().coerceIn(0, 255)
                            rayDotPaint.color = (ca shl 24) or coreRgb
                            canvas.drawCircle(hx, hz, coreR, rayDotPaint)
                        }

                        if (dx * hitNx + dz * hitNz > 0f) { hitNx = -hitNx; hitNz = -hitNz }
                        val ndot = dx * hitNx + dz * hitNz
                        dx -= 2f * ndot * hitNx
                        dz -= 2f * ndot * hitNz
                        if (hitClutter) {
                            val jitter = (((r * 37 + bounce * 19) % 11) - 5) * 0.065f
                            val cj = kotlin.math.cos(jitter)
                            val sj = kotlin.math.sin(jitter)
                            val tx = dx * cj - dz * sj
                            val tz = dx * sj + dz * cj
                            dx = tx; dz = tz
                        }
                        ox = nx + hitNx * 1e-3f
                        oz = nz + hitNz * 1e-3f
                        distSoFar = d1
                        bounce++
                    }
                }
            }
        }

        private fun drawCrossSection(canvas: Canvas, x: Float, y: Float, pw: Float, ph: Float) {
            val box = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#DD0F172A")
                style = Paint.Style.FILL
            }
            val border = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#475569")
                style = Paint.Style.STROKE
                strokeWidth = 1.5f
            }
            canvas.drawRect(x, y, x + pw, y + ph, box)
            canvas.drawRect(x, y, x + pw, y + ph, border)

            val ix = x + 12f
            val iw = pw - 24f
            val baseY = y + ph - 16f
            val wallTopY = y + 32f
            val peakY = y + 18f

            profilePath.reset()
            profilePath.moveTo(ix, baseY)
            when (ceilShape) {
                0 -> { // flat
                    profilePath.lineTo(ix, wallTopY)
                    profilePath.lineTo(ix + iw, wallTopY)
                }
                1 -> { // gable
                    profilePath.lineTo(ix, wallTopY + 6f)
                    profilePath.lineTo(ix + iw * 0.5f, peakY)
                    profilePath.lineTo(ix + iw, wallTopY + 6f)
                }
                else -> { // vault
                    profilePath.lineTo(ix, wallTopY + 10f)
                    profilePath.quadTo(ix + iw * 0.5f, peakY - 8f, ix + iw, wallTopY + 10f)
                }
            }
            profilePath.lineTo(ix + iw, baseY)
            profilePath.close()
            canvas.drawPath(profilePath, roomStroke)

            val ih = baseY - wallTopY
            fun toZx(zm: Float) = ix + (zm / max(0.5f, roomD)).coerceIn(0f, 1f) * iw
            fun toZy(ym: Float) = baseY - (ym / max(0.5f, roomH)).coerceIn(0f, 1.25f) * ih
            val obsFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
            val obsStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 1.2f }

            // Draw all user-added obstacles projected onto Z-Y cross section
            for (oi in 0 until obsCount) {
                val isCeil = (obsMat[oi] and 0x80) != 0
                val ox0 = toZx(obsZ[oi] - obsRz[oi])
                val ox1 = toZx(obsZ[oi] + obsRz[oi])
                val ow = max(4f, ox1 - ox0)
                val ch = ceilHeightAt(obsZ[oi] / max(0.5f, roomD))
                val oyTop = if (isCeil) toZy(ch) else if (obsShape[oi] == 0) toZy(ch) else toZy(min(ch * 0.65f, 2.2f))
                val oyBot = if (isCeil) toZy(max(0.5f, ch - 0.9f)) else baseY
                val mc = MAT_COLORS[(obsMat[oi] and 0x0F).coerceIn(0, MAT_COLORS.lastIndex)]
                obsFill.color = Color.argb(if (isCeil) 95 else 140, Color.red(mc), Color.green(mc), Color.blue(mc))
                obsStroke.color = mc
                canvas.drawRect(ox0, oyTop, ox0 + ow, max(oyTop + 2f, oyBot), obsFill)
                canvas.drawRect(ox0, oyTop, ox0 + ow, max(oyTop + 2f, oyBot), obsStroke)
            }

            // 1:1 vertical Y-Z particle reflection paths (floor + ceiling + walls + customObs)
            val rayPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
            val numZRays = 10
            val golden = 2.39996323f
            for (r in 0 until numZRays) {
                val yFrac = 1f - (2f * (r + 0.5f) / numZRays.toFloat())
                val radXZ = kotlin.math.sqrt(max(0f, 1f - yFrac * yFrac))
                val th = golden * r + srcYaw
                var oz = srcZ
                var oy = srcY.coerceIn(0.15f, max(0.2f, roomH - 0.15f))
                var dz = kotlin.math.sin(th) * radXZ
                var dy = yFrac
                val norm = kotlin.math.hypot(dz, dy)
                if (norm < 1e-4f) continue
                dz /= norm; dy /= norm
                var alpha = 115
                for (b in 0 until 4) {
                    var bestT = 1e9f; var nz = 0f; var ny = 0f
                    if (dy < -1e-4f) { val t = -oy / dy; if (t > 1e-3f && t < bestT) { bestT = t; nz = 0f; ny = 1f } }
                    if (dy >  1e-4f) {
                        val tc = (ceilHeightAt(oz / max(0.5f, roomD)) - oy) / dy
                        if (tc > 1e-3f && tc < bestT) {
                            val tc2 = (ceilHeightAt((oz + dz * tc) / max(0.5f, roomD)) - oy) / dy
                            if (tc2 > 1e-3f && tc2 < bestT) { bestT = tc2; nz = 0f; ny = -1f }
                        }
                    }
                    if (dz < -1e-4f) { val t = -oz / dz; if (t > 1e-3f && t < bestT) { bestT = t; nz = 1f; ny = 0f } }
                    if (dz >  1e-4f) { val t = (roomD - oz) / dz; if (t > 1e-3f && t < bestT) { bestT = t; nz = -1f; ny = 0f } }
                    for (oi in 0 until obsCount) {
                        if ((obsMat[oi] and 0x80) != 0) continue
                        val zMin = obsZ[oi] - obsRz[oi]; val zMax = obsZ[oi] + obsRz[oi]
                        val ch = ceilHeightAt(obsZ[oi] / max(0.5f, roomD))
                        val yTop = if (obsShape[oi] == 0) ch else min(ch * 0.65f, 2.2f)
                        if (dz > 1e-4f && oz < zMin) {
                            val t = (zMin - oz) / dz; val hy = oy + dy * t
                            if (t > 1e-3f && t < bestT && hy in 0f..yTop) { bestT = t; nz = -1f; ny = 0f }
                        } else if (dz < -1e-4f && oz > zMax) {
                            val t = (zMax - oz) / dz; val hy = oy + dy * t
                            if (t > 1e-3f && t < bestT && hy in 0f..yTop) { bestT = t; nz = 1f; ny = 0f }
                        }
                    }
                    if (bestT > 1e8f) break
                    val hz = oz + dz * bestT; val hy = oy + dy * bestT
                    rayPaint.strokeWidth = if (b == 0) 1.6f else 1.2f
                    rayPaint.color = if (b == 0) Color.argb(alpha, 245, 158, 11) else Color.argb(alpha, 56, 189, 248)
                    canvas.drawLine(toZx(oz), toZy(oy), toZx(hz), toZy(hy), rayPaint)
                    val nd = dz * nz + dy * ny
                    dz -= 2f * nd * nz; dy -= 2f * nd * ny
                    oz = hz + nz * 1e-3f; oy = hy + ny * 1e-3f
                    alpha = (alpha * 0.62f).toInt().coerceAtLeast(18)
                }
            }

            // Source & mic elevation dots
            val szNorm = (srcZ / roomD).coerceIn(0.08f, 0.92f)
            val mzNorm = (micZ / roomD).coerceIn(0.08f, 0.92f)
            val syNorm = (srcY / roomH).coerceIn(0.1f, 0.85f)
            val myNorm = (micY / roomH).coerceIn(0.1f, 0.85f)
            canvas.drawCircle(ix + szNorm * iw, baseY - syNorm * ih, 5f, srcPaint)
            canvas.drawCircle(ix + mzNorm * iw, baseY - myNorm * ih, 5f, micPaint)

            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.textSize = 18f
            tinyPaint.color = Color.parseColor("#CBD5E1")
            canvas.drawText(String.format(Locale.US, "Z 剖面 · %.1fm %s", roomH, CEIL_NAMES[ceilShape]), x + 8f, y + ph - 3f, tinyPaint)
            tinyPaint.textAlign = Paint.Align.RIGHT
            tinyPaint.color = Color.parseColor("#38BDF8")
            canvas.drawText("⇄ 放大", x + pw - 8f, y + 18f, tinyPaint)
            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.textSize = 21f
        }

        private fun ceilHeightAt(zNorm: Float): Float {
            val u = zNorm.coerceIn(0f, 1f)
            return when (ceilShape) {
                1 -> roomH * (0.80f + 0.35f * (1f - kotlin.math.abs(u - 0.5f) * 2f))
                2 -> {
                    val dx = (u - 0.5f) * 2f
                    roomH * (0.78f + 0.37f * kotlin.math.sqrt((1f - dx * dx).coerceAtLeast(0f)))
                }
                else -> roomH
            }
        }

        private fun drawFullElevation(canvas: Canvas, w: Float, h: Float) {
            val padX = 42f
            val topY = 92f
            val botY = h - 142f
            val availW = max(80f, w - padX * 2f)
            val availH = max(80f, botY - topY)
            val maxCeilH = roomH * if (ceilShape == 0) 1.0f else 1.15f
            zScaleX = availW / roomD.coerceAtLeast(0.5f)
            zScaleY = availH / maxCeilH.coerceAtLeast(0.5f)
            // Keep visual aspect comfortable without stretching vertically too far
            val s = min(zScaleX, zScaleY * 1.35f)
            zScaleX = s
            zScaleY = min(zScaleY, s * 1.25f)
            val drawW = roomD * zScaleX
            val drawH = maxCeilH * zScaleY
            val left = (w - drawW) * 0.5f
            zBaseY = topY + (availH + drawH) * 0.5f
            zRect.set(left, zBaseY - drawH, left + drawW, zBaseY)

            // Interior tint
            val tint = when (ceilMat) {
                0 -> "#161E29"
                1 -> "#102838"
                2 -> "#132234"
                3 -> "#241B14"
                4 -> "#122936"
                5 -> "#14241E"
                else -> "#211926"
            }
            roomFill.color = Color.parseColor(tint)

            // Build side elevation silhouette matching ceilShape
            profilePath.reset()
            profilePath.moveTo(zRect.left, zBaseY)
            val segs = if (ceilShape == 2) 28 else if (ceilShape == 1) 2 else 1
            for (i in 0..segs) {
                val u = i.toFloat() / segs.toFloat()
                val px = zRect.left + u * drawW
                val py = zBaseY - ceilHeightAt(u) * zScaleY
                profilePath.lineTo(px, py)
            }
            profilePath.lineTo(zRect.right, zBaseY)
            profilePath.close()
            canvas.drawPath(profilePath, roomFill)
            canvas.drawPath(profilePath, roomStroke)

            // Roof height drag handle bar
            val ridgeY = zBaseY - ceilHeightAt(0.5f) * zScaleY
            val handlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = if (dragMode == 12) Color.parseColor("#7DD3FC") else Color.parseColor("#38BDF8")
                style = Paint.Style.STROKE
                strokeWidth = 5f
                strokeCap = Paint.Cap.ROUND
            }
            val cx = zRect.centerX()
            canvas.drawLine(cx - 42f, ridgeY, cx + 42f, ridgeY, handlePaint)
            tinyPaint.textAlign = Paint.Align.CENTER
            tinyPaint.textSize = 20f
            tinyPaint.color = Color.parseColor("#7DD3FC")
            canvas.drawText(String.format(Locale.US, "↕ 顶高 %.1fm (%s)", roomH, CEIL_NAMES[ceilShape]), cx, ridgeY - 12f, tinyPaint)

            // Source & mic positions in side elevation
            val sx = zRect.left + srcZ.coerceIn(0f, roomD) * zScaleX
            val sy = zBaseY - srcY.coerceIn(0f, maxCeilH) * zScaleY
            val mx = zRect.left + micZ.coerceIn(0f, roomD) * zScaleX
            val my = zBaseY - micY.coerceIn(0f, maxCeilH) * zScaleY

            // Direct & vertical reflection rays (floor / ceiling / 2nd-order / front-back wall)
            val rayP = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
            fun drawBounce(z0: Float, y0: Float, z1: Float, y1: Float, rgb: Int, alpha: Int, width: Float) {
                rayP.color = (alpha shl 24) or rgb
                rayP.strokeWidth = width
                canvas.drawLine(
                    zRect.left + z0 * zScaleX, zBaseY - y0 * zScaleY,
                    zRect.left + z1 * zScaleX, zBaseY - y1 * zScaleY,
                    rayP
                )
            }

            // Direct line
            drawBounce(srcZ, srcY, micZ, micY, 0x38BDF8, 120, 2.2f)

            // 1st-order floor bounce (mirror src across y=0)
            val tFloor = srcY / max(0.05f, srcY + micY)
            val zFloor = (srcZ + (micZ - srcZ) * tFloor).coerceIn(0f, roomD)
            drawBounce(srcZ, srcY, zFloor, 0f, 0xFBBF24, 175, 2.4f)
            drawBounce(zFloor, 0f, micZ, micY, 0xFBBF24, 120, 2.0f)

            // 1st-order ceiling bounce (mirror src across local ceiling height)
            val midZNorm = (0.5f * (srcZ + micZ) / roomD.coerceAtLeast(0.5f)).coerceIn(0f, 1f)
            val cH = ceilHeightAt(midZNorm)
            val dUp = max(0.05f, cH - srcY)
            val dDn = max(0.05f, cH - micY)
            val zCeil = (srcZ + (micZ - srcZ) * (dUp / (dUp + dDn))).coerceIn(0f, roomD)
            val cHAtHit = ceilHeightAt(zCeil / roomD.coerceAtLeast(0.5f))
            drawBounce(srcZ, srcY, zCeil, cHAtHit, 0x38BDF8, 180, 2.4f)
            drawBounce(zCeil, cHAtHit, micZ, micY, 0x38BDF8, 120, 2.0f)

            // 2nd-order floor -> ceiling bounce (dimmer)
            val imgY2 = -srcY
            val t2a = (cHAtHit - micY) / max(0.1f, cHAtHit - imgY2)
            val z2b = (micZ + (srcZ - micZ) * t2a).coerceIn(0f, roomD)
            val z2a = (srcZ + (z2b - srcZ) * (srcY / max(0.05f, srcY + cHAtHit))).coerceIn(0f, roomD)
            val cH2 = ceilHeightAt(z2b / roomD.coerceAtLeast(0.5f))
            drawBounce(srcZ, srcY, z2a, 0f, 0xF59E0B, 85, 1.5f)
            drawBounce(z2a, 0f, z2b, cH2, 0xF59E0B, 68, 1.4f)
            drawBounce(z2b, cH2, micZ, micY, 0xF59E0B, 52, 1.2f)

            // Front (z=0) & Back (z=roomD) vertical wall bounces
            val tFront = srcZ / max(0.05f, srcZ + micZ)
            val yFront = (srcY + (micY - srcY) * tFront).coerceIn(0f, ceilHeightAt(0f))
            drawBounce(srcZ, srcY, 0f, yFront, 0xA78BFA, 110, 1.6f)
            drawBounce(0f, yFront, micZ, micY, 0xA78BFA, 72, 1.3f)
            val tBack = (roomD - srcZ) / max(0.05f, (roomD - srcZ) + (roomD - micZ))
            val yBack = (srcY + (micY - srcY) * tBack).coerceIn(0f, ceilHeightAt(1f))
            drawBounce(srcZ, srcY, roomD, yBack, 0xA78BFA, 110, 1.6f)
            drawBounce(roomD, yBack, micZ, micY, 0xA78BFA, 72, 1.3f)

            // Draw S & M dots with height labels
            canvas.drawCircle(sx, sy, 22f, Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#44F59E0B") })
            canvas.drawCircle(sx, sy, 13f, srcPaint)
            canvas.drawCircle(mx, my, 22f, Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#4438BDF8") })
            canvas.drawCircle(mx, my, 13f, micPaint)

            tinyPaint.textAlign = Paint.Align.CENTER
            tinyPaint.textSize = 20f
            tinyPaint.color = Color.parseColor("#FDE68A")
            canvas.drawText(String.format(Locale.US, "S %.1fm", srcY), sx, sy - 24f, tinyPaint)
            tinyPaint.color = Color.parseColor("#BAE6FD")
            canvas.drawText(String.format(Locale.US, "M %.1fm", micY), mx, my - 24f, tinyPaint)

            // Top HUD
            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.textSize = 22f
            tinyPaint.color = Color.parseColor("#E2E8F0")
            canvas.drawText(
                String.format(Locale.US, "Z 纵向剖面 %.1f×%.1fm %s (拖 S·M 调高度/前后 · 拖顶线调高)", roomD, roomH, CEIL_NAMES[ceilShape]),
                18f, 32f, tinyPaint
            )
            tinyPaint.textSize = 20f
            tinyPaint.color = Color.parseColor("#94A3B8")
            canvas.drawText(
                String.format(Locale.US, "S高 %.2fm (Z %.2fm) · M高 %.2fm (Z %.2fm) · 顶:%s 地:%s", srcY, srcZ, micY, micZ, MAT_NAMES[ceilMat], MAT_NAMES[floorMat]),
                18f, 58f, tinyPaint
            )
        }

        private fun drawMiniTopDown(canvas: Canvas, x: Float, y: Float, pw: Float, ph: Float) {
            val box = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#DD0F172A")
                style = Paint.Style.FILL
            }
            val border = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#38BDF8")
                style = Paint.Style.STROKE
                strokeWidth = 2.0f
            }
            canvas.drawRect(x, y, x + pw, y + ph, box)
            canvas.drawRect(x, y, x + pw, y + ph, border)

            val pad = 16f
            val iw = max(10f, pw - pad * 2f)
            val ih = max(10f, ph - 34f)
            val s = min(iw / roomW.coerceAtLeast(0.5f), ih / roomD.coerceAtLeast(0.5f))
            val rw = roomW * s
            val rd = roomD * s
            val rx = x + (pw - rw) * 0.5f
            val ry = y + 20f + (ih - rd) * 0.5f

            roomPolyPath.reset()
            if (polyPts.size >= 3) {
                polyPts.forEachIndexed { i, pt ->
                    val px = rx + pt.first * rw
                    val pz = ry + pt.second * rd
                    if (i == 0) roomPolyPath.moveTo(px, pz) else roomPolyPath.lineTo(px, pz)
                }
                roomPolyPath.close()
                canvas.drawPath(roomPolyPath, roomStroke)
            } else {
                canvas.drawRect(rx, ry, rx + rw, ry + rd, roomStroke)
            }
            canvas.drawCircle(rx + srcX * s, ry + srcZ * s, 5f, srcPaint)
            canvas.drawCircle(rx + micX * s, ry + micZ * s, 5f, micPaint)

            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.textSize = 18f
            tinyPaint.color = Color.parseColor("#CBD5E1")
            canvas.drawText("2D 平面", x + 8f, y + ph - 3f, tinyPaint)
            tinyPaint.textAlign = Paint.Align.RIGHT
            tinyPaint.color = Color.parseColor("#38BDF8")
            canvas.drawText("⇄ 返回", x + pw - 8f, y + 18f, tinyPaint)
            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.textSize = 21f
        }

        private fun intersectWall(ix: Float, iz: Float, mx: Float, mz: Float): Pair<Float, Float>? {
            val dx = mx - ix
            val dz = mz - iz
            if (ix < 0f && dx > 0.001f) return Pair(0f, (iz + dz * (-ix / dx)).coerceIn(0f, roomD))
            if (ix > roomW && dx < -0.001f) return Pair(roomW, (iz + dz * ((roomW - ix) / dx)).coerceIn(0f, roomD))
            if (iz < 0f && dz > 0.001f) return Pair((ix + dx * (-iz / dz)).coerceIn(0f, roomW), 0f)
            if (iz > roomD && dz < -0.001f) return Pair((ix + dx * ((roomD - iz) / dz)).coerceIn(0f, roomW), roomD)
            return null
        }

        override fun onTouchEvent(event: MotionEvent): Boolean {
            val tx = event.x
            val ty = event.y
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    if (insetRect.contains(tx, ty)) {
                        zViewMode = !zViewMode
                        dragMode = 0
                        invalidate()
                        return true
                    }
                    if (zViewMode) {
                        val sx = zRect.left + srcZ * zScaleX
                        val sy = zBaseY - srcY * zScaleY
                        val mx = zRect.left + micZ * zScaleX
                        val my = zBaseY - micY * zScaleY
                        val ridgeY = zBaseY - ceilHeightAt(0.5f) * zScaleY
                        dragMode = when {
                            hypot(tx - sx, ty - sy) < 48f -> 10
                            hypot(tx - mx, ty - my) < 48f -> 11
                            kotlin.math.abs(ty - ridgeY) < 34f && tx in (zRect.left..zRect.right) -> {
                                zRoofStartY = ty
                                zRoofStartH = roomH
                                zRoofStartScaleY = max(4f, zScaleY)
                                12
                            }
                            else -> 0
                        }
                        if (dragMode != 0) parent?.requestDisallowInterceptTouchEvent(true)
                        return dragMode != 0
                    }
                    val now = System.currentTimeMillis()
                    val isDoubleTap = (now - lastTapMs < 320L) && (hypot(tx - lastTapX, ty - lastTapY) < 60f)
                    lastTapMs = now
                    lastTapX = tx
                    lastTapY = ty

                    // Double-tap on a vertex deletes it (keep minimum triangle)
                    if (isDoubleTap && polyPts.size > 3) {
                        for (i in polyPts.indices) {
                            val px = roomRect.left + polyPts[i].first * roomRect.width()
                            val pz = roomRect.top + polyPts[i].second * roomRect.height()
                            if (hypot(tx - px, ty - pz) < 38f) {
                                polyPts.removeAt(i)
                                invalidateClutter()
                                pushPolygon()
                                return true
                            }
                        }
                    }

                    // Double-tap near any wall inserts a new vertex
                    if (isDoubleTap && polyPts.size < 16 && roomRect.width() > 20f && roomRect.height() > 20f) {
                        val nx = ((tx - roomRect.left) / roomRect.width()).coerceIn(-0.45f, 1.45f)
                        val nz = ((ty - roomRect.top) / roomRect.height()).coerceIn(-0.45f, 1.45f)
                        var bestEdge = -1
                        var bestDist = 0.14f
                        for (i in polyPts.indices) {
                            val a = polyPts[i]
                            val b = polyPts[(i + 1) % polyPts.size]
                            val abx = b.first - a.first; val abz = b.second - a.second
                            val len2 = abx * abx + abz * abz
                            val t = if (len2 > 1e-5f) (((nx - a.first) * abx + (nz - a.second) * abz) / len2).coerceIn(0f, 1f) else 0f
                            val d = hypot(nx - (a.first + abx * t), nz - (a.second + abz * t))
                            if (d < bestDist) { bestDist = d; bestEdge = i }
                        }
                        if (bestEdge >= 0) {
                            polyPts.add(bestEdge + 1, Pair(nx, nz))
                            invalidateClutter()
                            pushPolygon()
                            return true
                        }
                    }

                    val sBaseX = if (sourceMode == 1) (srcX - srcWidth * 0.5f).coerceIn(0.2f, roomW - 0.2f) else srcX
                    val srcAng = kotlin.math.atan2(kotlin.math.cos(srcYaw), kotlin.math.sin(srcYaw))
                    val sHx = wx(sBaseX) + kotlin.math.cos(srcAng) * 84f
                    val sHz = wz(srcZ) + kotlin.math.sin(srcAng) * 84f
                    val micAng = kotlin.math.atan2(-kotlin.math.cos(micYaw), -kotlin.math.sin(micYaw))
                    val mHx = wx(micX) + kotlin.math.cos(micAng) * 88f
                    val mHz = wz(micZ) + kotlin.math.sin(micAng) * 88f

                    val dSrcHandle = hypot(tx - sHx, ty - sHz)
                    val dMicHandle = hypot(tx - mHx, ty - mHz)
                    val dCorner = hypot(tx - roomRect.right, ty - roomRect.bottom)
                    var dSrcL = 1e9f
                    var dSrcR = 1e9f
                    var dSrcMid = 1e9f
                    var lxM = srcX
                    var rxM = srcX
                    if (sourceMode == 1) {
                        val hw = srcWidth * 0.5f
                        lxM = (srcX - hw).coerceIn(0.2f, roomW - 0.2f)
                        rxM = (srcX + hw).coerceIn(0.2f, roomW - 0.2f)
                        dSrcL = hypot(tx - wx(lxM), ty - wz(srcZ))
                        dSrcR = hypot(tx - wx(rxM), ty - wz(srcZ))
                        dSrcMid = hypot(tx - 0.5f * (wx(lxM) + wx(rxM)), ty - wz(srcZ))
                    }
                    val dSrc = hypot(tx - wx(srcX), ty - wz(srcZ))
                    val dMic = hypot(tx - wx(micX), ty - wz(micZ))
                    var hitVert = -1
                    for (i in polyPts.indices) {
                        val px = roomRect.left + polyPts[i].first * roomRect.width()
                        val pz = roomRect.top + polyPts[i].second * roomRect.height()
                        if (hypot(tx - px, ty - pz) < 34f) { hitVert = i; break }
                    }
                    var hitEdge = -1
                    var bestEdgeD = 28f
                    for (i in polyPts.indices) {
                        val j = (i + 1) % polyPts.size
                        val ax = roomRect.left + polyPts[i].first * roomRect.width()
                        val az = roomRect.top + polyPts[i].second * roomRect.height()
                        val bx = roomRect.left + polyPts[j].first * roomRect.width()
                        val bz = roomRect.top + polyPts[j].second * roomRect.height()
                        val ex = bx - ax; val ez = bz - az
                        val l2 = ex * ex + ez * ez
                        val t = if (l2 > 1e-4f) (((tx - ax) * ex + (ty - az) * ez) / l2).coerceIn(0f, 1f) else 0f
                        val ed = hypot(tx - (ax + ex * t), ty - (az + ez * t))
                        if (ed < bestEdgeD) { bestEdgeD = ed; hitEdge = i }
                    }
                    dragMode = when {
                        dSrcHandle < 38f -> 5
                        dMicHandle < 38f -> 6
                        dCorner < 50f -> {
                            resizeStartX = tx
                            resizeStartY = ty
                            resizeStartW = roomW
                            resizeStartD = roomD
                            resizeStartScale = max(10f, scale)
                            resizeOriginX = roomRect.left
                            resizeOriginY = roomRect.top
                            resizeLocked = true
                            3
                        }
                        sourceMode == 1 && dSrcMid < 34f -> 1
                        sourceMode == 1 && (dSrcL < 42f || dSrcR < 42f) -> {
                            if (dSrcL <= dSrcR) { stereoFixedX = rxM; 7 } else { stereoFixedX = lxM; 8 }
                        }
                        dSrc < 48f -> 1
                        dMic < 48f -> 2
                        hitVert >= 0 -> { dragVertexIdx = hitVert; 4 }
                        run {
                            if (selectedObs in 0 until obsCount) {
                                val soi = selectedObs
                                val sci = obsCat[soi]
                                val isWm = sci in ITEM_CATALOG.indices && ITEM_CATALOG[sci].wallMount
                                if (!isWm) {
                                    val ocx = wx(obsX[soi]); val ocz = wz(obsZ[soi])
                                    val hOff = max(obsRx[soi], obsRz[soi]) * scale + 34f
                                    val hx = ocx + kotlin.math.cos(obsAngle[soi]) * hOff
                                    val hz = ocz + kotlin.math.sin(obsAngle[soi]) * hOff
                                    hypot(tx - hx, ty - hz) < 34f
                                } else false
                            } else false
                        } -> 14
                        run {
                            var foundObs = -1
                            for (oi in obsCount - 1 downTo 0) {
                                val ocx = wx(obsX[oi]); val ocz = wz(obsZ[oi])
                                if (hypot(tx - ocx, ty - ocz) < max(36f, max(obsRx[oi], obsRz[oi]) * scale)) {
                                    foundObs = oi; break
                                }
                            }
                            if (foundObs >= 0) { selectedObs = foundObs; syncCadButtons(); true } else false
                        } -> 13
                        hitEdge >= 0 -> {
                            selectedWall = hitEdge
                            syncCadButtons()
                            dragEdgeIdx = hitEdge
                            edgeOrigPts = polyPts.map { Pair(it.first, it.second) }
                            edgeStartX = (tx - roomRect.left) / scale
                            edgeStartZ = (ty - roomRect.top) / scale
                            val j = (hitEdge + 1) % polyPts.size
                            val ax = edgeOrigPts[hitEdge].first * roomW
                            val az = edgeOrigPts[hitEdge].second * roomD
                            val bx = edgeOrigPts[j].first * roomW
                            val bz = edgeOrigPts[j].second * roomD
                            val elen = hypot(bx - ax, bz - az).coerceAtLeast(1e-4f)
                            edgeNx = -(bz - az) / elen
                            edgeNz = (bx - ax) / elen
                            edgeDeltaM = 0f
                            9
                        }
                        else -> 0
                    }
                    if (dragMode != 0) parent?.requestDisallowInterceptTouchEvent(true)
                    return dragMode != 0
                }
                MotionEvent.ACTION_MOVE -> {
                    if (dragMode == 1) {
                        srcX = ((tx - roomRect.left) / scale).coerceIn(0.3f, roomW - 0.3f)
                        srcZ = ((ty - roomRect.top) / scale).coerceIn(0.3f, roomD - 0.3f)
                        pushAll()
                    } else if (dragMode == 7) {
                        val curX = ((tx - roomRect.left) / scale).coerceIn(0.2f, (stereoFixedX - 0.2f).coerceAtLeast(0.2f))
                        srcX = 0.5f * (curX + stereoFixedX)
                        srcWidth = (stereoFixedX - curX).coerceIn(0.2f, min(6.0f, roomW - 0.4f))
                        srcZ = ((ty - roomRect.top) / scale).coerceIn(0.3f, roomD - 0.3f)
                        widthSeek.progress = ((srcWidth - 0.2f) * 10f).toInt().coerceIn(0, 58)
                        widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)
                        pushAll()
                    } else if (dragMode == 8) {
                        val curX = ((tx - roomRect.left) / scale).coerceIn((stereoFixedX + 0.2f).coerceAtMost(roomW - 0.2f), roomW - 0.2f)
                        srcX = 0.5f * (stereoFixedX + curX)
                        srcWidth = (curX - stereoFixedX).coerceIn(0.2f, min(6.0f, roomW - 0.4f))
                        srcZ = ((ty - roomRect.top) / scale).coerceIn(0.3f, roomD - 0.3f)
                        widthSeek.progress = ((srcWidth - 0.2f) * 10f).toInt().coerceIn(0, 58)
                        widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)
                        pushAll()
                    } else if (dragMode == 9 && dragEdgeIdx in polyPts.indices && edgeOrigPts.size == polyPts.size) {
                        val curX = (tx - roomRect.left) / scale
                        val curZ = (ty - roomRect.top) / scale
                        val rawDelta = (curX - edgeStartX) * edgeNx + (curZ - edgeStartZ) * edgeNz
                        edgeDeltaM = kotlin.math.round(rawDelta * 10f) / 10f
                        val i0 = dragEdgeIdx
                        val i1 = (dragEdgeIdx + 1) % polyPts.size
                        val offX = edgeNx * edgeDeltaM / roomW.coerceAtLeast(0.5f)
                        val offZ = edgeNz * edgeDeltaM / roomD.coerceAtLeast(0.5f)
                        polyPts[i0] = Pair((edgeOrigPts[i0].first + offX).coerceIn(-0.45f, 1.45f), (edgeOrigPts[i0].second + offZ).coerceIn(-0.45f, 1.45f))
                        polyPts[i1] = Pair((edgeOrigPts[i1].first + offX).coerceIn(-0.45f, 1.45f), (edgeOrigPts[i1].second + offZ).coerceIn(-0.45f, 1.45f))
                        invalidateClutter()
                        pushPolygon()
                    } else if (dragMode == 2) {
                        micX = ((tx - roomRect.left) / scale).coerceIn(0.3f, roomW - 0.3f)
                        micZ = ((ty - roomRect.top) / scale).coerceIn(0.3f, roomD - 0.3f)
                        pushAll()
                    } else if (dragMode == 3) {
                        // Proportional scaling keeps S & M visually anchored in the room!
                        val oldW = roomW.coerceAtLeast(0.5f)
                        val oldD = roomD.coerceAtLeast(0.5f)
                        val nw = (resizeStartW + (tx - resizeStartX) / resizeStartScale).coerceIn(2.0f, 80.0f)
                        val nd = (resizeStartD + (ty - resizeStartY) / resizeStartScale).coerceIn(2.0f, 80.0f)
                        val sxRatio = nw / oldW
                        val szRatio = nd / oldD
                        roomW = nw
                        roomD = nd
                        srcX = (srcX * sxRatio).coerceIn(0.3f, roomW - 0.3f)
                        srcZ = (srcZ * szRatio).coerceIn(0.3f, roomD - 0.3f)
                        micX = (micX * sxRatio).coerceIn(0.3f, roomW - 0.3f)
                        micZ = (micZ * szRatio).coerceIn(0.3f, roomD - 0.3f)
                        pushAll()
                    } else if (dragMode == 5) {
                        val sBaseX = if (sourceMode == 1) (srcX - srcWidth * 0.5f).coerceIn(0.2f, roomW - 0.2f) else srcX
                        srcYaw = kotlin.math.atan2(tx - wx(sBaseX), ty - wz(srcZ))
                        pushAll()
                    } else if (dragMode == 6) {
                        micYaw = kotlin.math.atan2(-(tx - wx(micX)), -(ty - wz(micZ)))
                        pushAll()
                    } else if (dragMode == 4 && dragVertexIdx in polyPts.indices) {
                        val nx = ((tx - roomRect.left) / roomRect.width()).coerceIn(-0.45f, 1.45f)
                        val nz = ((ty - roomRect.top) / roomRect.height()).coerceIn(-0.45f, 1.45f)
                        polyPts[dragVertexIdx] = Pair(nx, nz)
                        invalidateClutter()
                        pushPolygon()
                    } else if (dragMode == 10) {
                        srcZ = ((tx - zRect.left) / max(1f, zScaleX)).coerceIn(0.25f, (roomD - 0.25f).coerceAtLeast(0.25f))
                        val maxY = (ceilHeightAt(srcZ / roomD.coerceAtLeast(0.5f)) - 0.2f).coerceAtLeast(0.4f)
                        srcY = ((zBaseY - ty) / max(1f, zScaleY)).coerceIn(0.25f, maxY)
                        pushAll()
                    } else if (dragMode == 11) {
                        micZ = ((tx - zRect.left) / max(1f, zScaleX)).coerceIn(0.25f, (roomD - 0.25f).coerceAtLeast(0.25f))
                        val maxY = (ceilHeightAt(micZ / roomD.coerceAtLeast(0.5f)) - 0.2f).coerceAtLeast(0.4f)
                        micY = ((zBaseY - ty) / max(1f, zScaleY)).coerceIn(0.25f, maxY)
                        pushAll()
                    } else if (dragMode == 13 && selectedObs in 0 until obsCount) {
                        val oi = selectedObs
                        obsX[oi] = ((tx - roomRect.left) / max(1f, scale)).coerceIn(0.2f, (roomW - 0.2f).coerceAtLeast(0.2f))
                        obsZ[oi] = ((ty - roomRect.top) / max(1f, scale)).coerceIn(0.2f, (roomD - 0.2f).coerceAtLeast(0.2f))
                        val ci = obsCat[oi]
                        if (ci in ITEM_CATALOG.indices) {
                            val def = ITEM_CATALOG[ci]
                            if (def.wallMount || def.wallSnap) snapObsToWallIfNeeded(oi, def.wallMount, def.wallSnap)
                        }
                        separateSolidObstacle(oi)
                        pushObstacles()
                    } else if (dragMode == 14 && selectedObs in 0 until obsCount) {
                        val oi = selectedObs
                        val ocx = wx(obsX[oi]); val ocz = wz(obsZ[oi])
                        if (obsShape[oi] == 0) {
                            val ci = obsCat[oi]
                            val minR = if (ci in ITEM_CATALOG.indices) ITEM_CATALOG[ci].minRx else 0.15f
                            val maxR = if (ci in ITEM_CATALOG.indices) ITEM_CATALOG[ci].maxRx else 2.00f
                            val rM = ((kotlin.math.hypot(tx - ocx, ty - ocz) - 18f) / max(1f, scale)).coerceIn(minR, maxR)
                            obsRx[oi] = rM
                            obsRz[oi] = rM
                        } else {
                            obsAngle[oi] = kotlin.math.atan2(ty - ocz, tx - ocx)
                        }
                        pushObstacles()
                    } else if (dragMode == 12) {
                        roomH = (zRoofStartH + (zRoofStartY - ty) / zRoofStartScaleY).coerceIn(2.0f, 18.0f)
                        srcY = srcY.coerceIn(0.25f, (ceilHeightAt(srcZ / roomD.coerceAtLeast(0.5f)) - 0.2f).coerceAtLeast(0.4f))
                        micY = micY.coerceIn(0.25f, (ceilHeightAt(micZ / roomD.coerceAtLeast(0.5f)) - 0.2f).coerceAtLeast(0.4f))
                        pushAll()
                    }
                    return dragMode != 0
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    dragMode = 0
                    dragEdgeIdx = -1
                    resizeLocked = false
                    parent?.requestDisallowInterceptTouchEvent(false)
                    invalidate()
                    return true
                }
            }
            return super.onTouchEvent(event)
        }
    }
}
