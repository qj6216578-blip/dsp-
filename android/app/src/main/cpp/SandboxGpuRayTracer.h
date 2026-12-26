#pragma once

#if defined(__ANDROID__)

#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <android/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace remotejsfx {

// Generic Android OpenGL ES 3.1 Compute Shader 3D Acoustic Ray Tracer.
// - Works on any GLES 3.1+ GPU (Adreno, Mali, Xclipse, etc.), no vendor hardcoding.
// - Traces up to 2048 Fibonacci-sphere rays x 8 bounces in parallel on the GPU
//   (32x denser than the old 64-ray CPU path) with polygon walls, openings,
//   all 4 ceiling shapes, custom 3D obstacles, dual-band absorption, stochastic
//   scattering, and stereo ear/directivity binning into 256 temporal ER buckets.
// - Safe automatic fallback to CPU ray tracing if EGL/GLES 3.1 is unavailable.
class SandboxGpuRayTracer {
public:
    static constexpr int kMaxPolyVerts = 32;
    static constexpr int kMaxOpenings  = 8;
    static constexpr int kMaxObstacles = 12;
    static constexpr int kMaxMats      = 7;
    static constexpr int kNumBins      = 256; // 0.95 ms resolution -> ~243 ms 3D ER response
    static constexpr float kBinMs      = 0.95f;
    static constexpr float kFixedScale = 65536.0f;

    struct GpuParams {
        float width, depth, height, sampleRate;
        float srcX, srcY, srcZ, srcYaw;
        float micX, micY, micZ, micYaw;
        float wallReflLow, wallReflHigh, floorReflLow, floorReflHigh;
        float ceilReflLow, ceilReflHigh, clutter, maxDist;
        int   polyCount, openingCount, obsCount, ceilShape;
        int   micMode, numRays, maxBounces, fromRight;
        float polyX[kMaxPolyVerts];
        float polyZ[kMaxPolyVerts];
        int   wallMats[kMaxPolyVerts];
        float opWallT0T1Ratio[kMaxOpenings * 4]; // x=wallIdx, y=t0, z=t1, w=openRatio
        int   opCurtain[kMaxOpenings];
        float obsPosRxRz[kMaxObstacles * 4];     // x=x, y=z, z=rx, w=rz
        float obsMeta[kMaxObstacles * 4];        // x=angle, y=shape, z=mat, w=isCeil
        float obsHeight[kMaxObstacles * 4];      // x=yBot, y=yTop, z=0, w=0
        float matAlphaLow[kMaxMats];
        float matAlphaHigh[kMaxMats];
        float matScatter[kMaxMats];
    };

    struct BinResult {
        float delayMs = 0.0f;
        float gainL = 0.0f;
        float gainR = 0.0f;
        float dampCoeff = 0.35f;
        float shadowL = 0.0f;
        float shadowR = 0.0f;
        float itdMs = 0.0f;
        uint32_t hits = 0;
    };

    SandboxGpuRayTracer() = default;
    ~SandboxGpuRayTracer() { release(); }

    SandboxGpuRayTracer(const SandboxGpuRayTracer&) = delete;
    SandboxGpuRayTracer& operator=(const SandboxGpuRayTracer&) = delete;

    bool isAvailable() {
        std::lock_guard<std::mutex> lk(mu_);
        return ensureInitLocked();
    }

    std::string getLastStatus() {
        std::lock_guard<std::mutex> lk(mu_);
        return lastStatus_;
    }

    bool trace(const GpuParams& gp, std::vector<BinResult>& outBins, float& outGpuMs, uint32_t& outTotalHits) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!workerStarted_) {
            workerStop_ = false;
            workerStarted_ = true;
            worker_ = std::thread([this]() { workerLoop(); });
        }
        jobParams_ = gp;
        jobReady_ = true;
        jobDone_ = false;
        cvWork_.notify_one();
        cvDone_.wait(lk, [this]() { return jobDone_ || workerStop_; });
        outBins = std::move(jobBins_);
        outGpuMs = jobGpuMs_;
        outTotalHits = jobTotalHits_;
        return jobOk_;
    }

    void workerLoop() {
        std::unique_lock<std::mutex> lk(mu_);
        while (true) {
            cvWork_.wait(lk, [this]() { return jobReady_ || workerStop_; });
            if (workerStop_) {
                releaseEglOnOwnerThread();
                return;
            }
            GpuParams gp = jobParams_;
            jobReady_ = false;
            lk.unlock();

            std::vector<BinResult> bins;
            float gpuMs = 0.0f;
            uint32_t totalHits = 0;
            const bool ok = traceOnOwnerThread(gp, bins, gpuMs, totalHits);

            lk.lock();
            jobBins_ = std::move(bins);
            jobGpuMs_ = gpuMs;
            jobTotalHits_ = totalHits;
            jobOk_ = ok;
            jobDone_ = true;
            cvDone_.notify_all();
        }
    }

    bool traceOnOwnerThread(const GpuParams& gp, std::vector<BinResult>& outBins, float& outGpuMs, uint32_t& outTotalHits) {
        outBins.clear();
        outGpuMs = 0.0f;
        outTotalHits = 0;

        if (!ensureInitLocked()) return false;
        if (!eglCurrentOnOwner_) {
            if (eglMakeCurrent(display_, surface_, surface_, context_) == EGL_FALSE) {
                lastStatus_ = "make_cur";
                __android_log_print(ANDROID_LOG_WARN, "RemoteJSFX", "[SBX_GPU] eglMakeCurrent failed err=0x%x", eglGetError());
                return false;
            }
            eglCurrentOnOwner_ = true;
        }

        const auto tStart = std::chrono::steady_clock::now();

        // Pack scene SSBO (std430 vec4-aligned layout)
        SceneSsbo ssbo{};
        ssbo.dim = { gp.width, gp.depth, gp.height, gp.sampleRate };
        ssbo.src = { gp.srcX, gp.srcY, gp.srcZ, gp.srcYaw };
        ssbo.mic = { gp.micX, gp.micY, gp.micZ, gp.micYaw };
        ssbo.refl0 = { gp.wallReflLow, gp.wallReflHigh, gp.floorReflLow, gp.floorReflHigh };
        ssbo.refl1 = { gp.ceilReflLow, gp.ceilReflHigh, gp.clutter, gp.maxDist };
        ssbo.counts = { gp.polyCount, gp.openingCount, gp.obsCount, gp.ceilShape };
        ssbo.cfg = { gp.micMode, gp.numRays, gp.maxBounces, gp.fromRight };
        for (int i = 0; i < kMaxPolyVerts; ++i) {
            ssbo.poly[i] = { gp.polyX[i] * gp.width, gp.polyZ[i] * gp.depth, float(gp.wallMats[i]), 0.0f };
        }
        for (int i = 0; i < kMaxOpenings; ++i) {
            ssbo.openings[i] = {
                gp.opWallT0T1Ratio[i * 4 + 0],
                gp.opWallT0T1Ratio[i * 4 + 1],
                gp.opWallT0T1Ratio[i * 4 + 2],
                gp.opWallT0T1Ratio[i * 4 + 3]
            };
            ssbo.opCurtain[i] = { gp.opCurtain[i], 0, 0, 0 };
        }
        for (int i = 0; i < kMaxObstacles; ++i) {
            ssbo.obsPos[i] = {
                gp.obsPosRxRz[i * 4 + 0],
                gp.obsPosRxRz[i * 4 + 1],
                gp.obsPosRxRz[i * 4 + 2],
                gp.obsPosRxRz[i * 4 + 3]
            };
            ssbo.obsMeta[i] = {
                gp.obsMeta[i * 4 + 0],
                gp.obsMeta[i * 4 + 1],
                gp.obsMeta[i * 4 + 2],
                gp.obsMeta[i * 4 + 3]
            };
            ssbo.obsHeight[i] = {
                gp.obsHeight[i * 4 + 0],
                gp.obsHeight[i * 4 + 1],
                0.0f,
                0.0f
            };
        }
        for (int i = 0; i < kMaxMats; ++i) {
            ssbo.mats[i] = { gp.matAlphaLow[i], gp.matAlphaHigh[i], gp.matScatter[i], 0.0f };
        }

        // Upload scene data
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssboScene_);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(SceneSsbo), &ssbo);

        // Zero output bins (kNumBins * 8 uint32)
        static const uint32_t kZero[kNumBins * 8]{};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssboBins_);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(kZero), kZero);

        glUseProgram(program_);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssboScene_);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssboBins_);

        const GLuint groups = static_cast<GLuint>((gp.numRays + 63) / 64);
        glDispatchCompute(groups, 1, 1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);

        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssboBins_);
        const uint32_t* mapped = static_cast<const uint32_t*>(
            glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, sizeof(kZero), GL_MAP_READ_BIT));
        if (!mapped) {
            lastStatus_ = "map_null";
            return false;
        }

        const float invNumRays = 1.0f / static_cast<float>(std::max(1, gp.numRays));
        outBins.reserve(kNumBins);
        uint32_t totalHits = 0;
        for (int b = 0; b < kNumBins; ++b) {
            const uint32_t* row = mapped + b * 8;
            const uint32_t hits = row[0];
            if (hits == 0) continue;
            totalHits += hits;
            const float invHits = 1.0f / static_cast<float>(hits);
            BinResult br;
            br.delayMs = (static_cast<float>(b) + 0.5f) * kBinMs;
            // Energy-preserving RMS-like scaling across high ray count
            br.gainL = (static_cast<float>(row[1]) / kFixedScale) * invNumRays;
            br.gainR = (static_cast<float>(row[2]) / kFixedScale) * invNumRays;
            br.dampCoeff = std::clamp((static_cast<float>(row[3]) / kFixedScale) * invHits, 0.24f, 0.94f);
            br.shadowL = std::clamp((static_cast<float>(row[4]) / kFixedScale) * invHits, 0.0f, 0.90f);
            br.shadowR = std::clamp((static_cast<float>(row[5]) / kFixedScale) * invHits, 0.0f, 0.90f);
            // Signed ITD stored biased by +1.0 ms inside fixed-point uint
            br.itdMs = (static_cast<float>(row[6]) / kFixedScale) * invHits - 1.0f;
            br.hits = hits;
            outBins.push_back(br);
        }
        glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        const auto tEnd = std::chrono::steady_clock::now();
        outGpuMs = std::chrono::duration<float, std::milli>(tEnd - tStart).count();
        outTotalHits = totalHits;
        if (outBins.empty()) { lastStatus_ = "0_bins"; return false; }
        lastStatus_ = "ok";
        return true;
    }

private:
    struct F4 { float x, y, z, w; };
    struct I4 { int x, y, z, w; };

    struct SceneSsbo {
        F4 dim;
        F4 src;
        F4 mic;
        F4 refl0;
        F4 refl1;
        I4 counts;
        I4 cfg;
        F4 poly[kMaxPolyVerts];
        F4 openings[kMaxOpenings];
        I4 opCurtain[kMaxOpenings];
        F4 obsPos[kMaxObstacles];
        F4 obsMeta[kMaxObstacles];
        F4 obsHeight[kMaxObstacles];
        F4 mats[kMaxMats];
    };

    bool ensureInitLocked() {
        if (initAttempted_) return ready_;
        initAttempted_ = true;

        display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display_ == EGL_NO_DISPLAY) {
            lastStatus_ = "no_egl";
            __android_log_print(ANDROID_LOG_WARN, "RemoteJSFX", "[SBX_GPU] eglGetDisplay failed, using CPU fallback");
            return false;
        }
        EGLint major = 0, minor = 0;
        if (!eglInitialize(display_, &major, &minor)) {
            lastStatus_ = "egl_init";
            __android_log_print(ANDROID_LOG_WARN, "RemoteJSFX", "[SBX_GPU] eglInitialize failed, using CPU fallback");
            return false;
        }

        const EGLint cfgAttribs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_NONE
        };
        EGLConfig cfg = nullptr;
        EGLint numCfg = 0;
        if (!eglChooseConfig(display_, cfgAttribs, &cfg, 1, &numCfg) || numCfg < 1) {
            lastStatus_ = "no_cfg";
            __android_log_print(ANDROID_LOG_WARN, "RemoteJSFX", "[SBX_GPU] No GLES3 EGLConfig, using CPU fallback");
            return false;
        }

        const EGLint pbufAttribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        surface_ = eglCreatePbufferSurface(display_, cfg, pbufAttribs);
        if (surface_ == EGL_NO_SURFACE) return false;

        const EGLint ctxAttribs[] = {
            EGL_CONTEXT_MAJOR_VERSION, 3,
            EGL_CONTEXT_MINOR_VERSION, 1,
            EGL_NONE
        };
        context_ = eglCreateContext(display_, cfg, EGL_NO_CONTEXT, ctxAttribs);
        if (context_ == EGL_NO_CONTEXT) {
            lastStatus_ = "no_gles31";
            __android_log_print(ANDROID_LOG_WARN, "RemoteJSFX", "[SBX_GPU] GLES 3.1 context unavailable, using CPU fallback");
            return false;
        }

        if (!eglMakeCurrent(display_, surface_, surface_, context_)) {
            return false;
        }

        const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX", "[SBX_GPU] Init GLES3.1 renderer=%s version=%s",
                            renderer ? renderer : "?", version ? version : "?");

        const char* csSrc = R"GLSL(#version 310 es
precision highp float;
precision highp int;

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(std430, binding = 0) readonly buffer SceneBuf {
    vec4 dim;         // x=W, y=D, z=H, w=sr
    vec4 src;         // x,y,z,yaw
    vec4 mic;         // x,y,z,yaw
    vec4 refl0;       // wallL, wallH, floorL, floorH
    vec4 refl1;       // ceilL, ceilH, clutter, maxDist
    ivec4 counts;     // polyCount, openingCount, obsCount, ceilShape
    ivec4 cfg;        // micMode, numRays, maxBounces, fromRight
    vec4 poly[32];    // x, z, wallMat, 0
    vec4 openings[8]; // wallIdx, t0, t1, openRatio
    ivec4 opCurtain[8];
    vec4 obsPos[12];  // x, z, rx, rz
    vec4 obsMeta[12];   // angle, shape, mat, isCeil
    vec4 obsHeight[12]; // yBot, yTop, 0, 0
    vec4 mats[7];       // alphaLow, alphaHigh, scatter, 0
};

// 256 bins * 8 uint32: [0]=hits, [1]=gainL, [2]=gainR, [3]=dampSum, [4]=shLSum, [5]=shRSum, [6]=itdSumBiased, [7]=reserved
layout(std430, binding = 1) buffer BinBuf {
    uint bins[];
};

const float kPi = 3.14159265359;
const float kGolden = 2.39996323;
const float kSpeed = 343.0;
const float kBinMs = 0.95;
const float kScale = 65536.0;

uint pcg(inout uint state) {
    state = state * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float rand01(inout uint state) {
    return float(pcg(state)) * (1.0 / 4294967296.0);
}

float ceilHeightAt(float x, float z) {
    float H = dim.z;
    int shape = counts.w;
    if (shape == 0) return H;
    float nx = clamp(x / max(0.5, dim.x), 0.0, 1.0);
    float nz = clamp(z / max(0.5, dim.y), 0.0, 1.0);
    if (shape == 1) return H * (1.0 + 0.45 * (1.0 - abs(nx * 2.0 - 1.0)));
    if (shape == 2) return H * (0.85 + 0.35 * nz);
    float u = nx * 2.0 - 1.0;
    return H * (0.9 + 0.5 * sqrt(max(0.0, 1.0 - u * u)));
}

bool raySegHit2D(vec2 o, vec2 d, vec2 a, vec2 b, out float t, out float u, out vec2 nrm) {
    vec2 e = b - a;
    float det = d.x * e.y - d.y * e.x;
    if (abs(det) < 1e-6) return false;
    vec2 oa = a - o;
    float invDet = 1.0 / det;
    t = (oa.x * e.y - oa.y * e.x) * invDet;
    u = (oa.x * d.y - oa.y * d.x) * invDet;
    if (t > 1e-3 && u >= 0.0 && u <= 1.0) {
        nrm = normalize(vec2(-e.y, e.x));
        if (dot(nrm, d) > 0.0) nrm = -nrm;
        return true;
    }
    return false;
}

float micPolar(float fwdDot, int mode) {
    if (mode == 2 || mode == 5) return 1.0; // AB / Mono omni
    if (mode == 4) return abs(fwdDot);      // MS figure-8 side proxy
    if (mode == 1) return clamp(0.5 + 0.5 * fwdDot, 0.08, 1.0); // ORTF cardioid
    if (mode == 3) return clamp(0.35 + 0.65 * fwdDot, 0.06, 1.0); // XY hyper
    return clamp(0.55 + 0.45 * fwdDot, 0.12, 1.0); // Binaural
}

void main() {
    int rid = int(gl_GlobalInvocationID.x);
    int numRays = cfg.y;
    if (rid >= numRays) return;

    int maxBounces = cfg.z;
    int nPoly = counts.x;
    int nOps = counts.y;
    int nObs = counts.z;
    float maxDist = refl1.w;

    float yFrac = 1.0 - (2.0 * (float(rid) + 0.5) / float(numRays));
    float radXZ = sqrt(max(0.0, 1.0 - yFrac * yFrac));
    float theta = kGolden * float(rid) + src.w;

    vec3 pos = vec3(src.x, clamp(src.y, 0.15, dim.z - 0.15), src.z);
    vec3 dir = normalize(vec3(cos(theta) * radXZ, yFrac, sin(theta) * radXZ));
    float distSoFar = 0.0;
    float att = 1.0;
    uint rng = uint(rid) * 1973u + 9277u + uint(cfg.w) * 26699u;

    vec2 micFwd = vec2(-sin(mic.w), -cos(mic.w));
    vec2 micRight = vec2(cos(mic.w), -sin(mic.w));

    for (int bounce = 0; bounce < maxBounces; ++bounce) {
        if (distSoFar >= maxDist) break;

        float bestT = 1e9;
        float bestU = 0.0;
        vec3 hitN = vec3(0.0, 1.0, 0.0);
        int hitKind = -1; // 0=wall, 2=obs, 3=floor, 4=ceil
        int hitWall = -1;
        int hitObs = -1;

        // Floor (y = 0)
        if (dir.y < -1e-4) {
            float tf = -pos.y / dir.y;
            if (tf > 1e-3 && tf < bestT) {
                bestT = tf; hitN = vec3(0.0, 1.0, 0.0); hitKind = 3;
            }
        }
        // Ceiling
        if (dir.y > 1e-4) {
            float ch0 = ceilHeightAt(pos.x, pos.z);
            float tc = (ch0 - pos.y) / dir.y;
            if (tc > 1e-3 && tc < bestT) {
                float ch1 = ceilHeightAt(pos.x + dir.x * tc, pos.z + dir.z * tc);
                float tc2 = (ch1 - pos.y) / dir.y;
                if (tc2 > 1e-3 && tc2 < bestT) {
                    bestT = tc2; hitN = vec3(0.0, -1.0, 0.0); hitKind = 4;
                }
            }
        }

        // Polygon walls + custom obstacles
        float hLen = length(dir.xz);
        if (hLen > 1e-4) {
            float invH = 1.0 / hLen;
            vec2 hd = dir.xz * invH;
            for (int i = 0; i < nPoly; ++i) {
                int j = (i + 1) % nPoly;
                float t2d, u; vec2 wn;
                if (raySegHit2D(pos.xz, hd, poly[i].xy, poly[j].xy, t2d, u, wn)) {
                    float t3d = t2d * invH;
                    if (t3d < bestT) {
                        bestT = t3d; bestU = u;
                        hitN = vec3(wn.x, 0.0, wn.y);
                        hitKind = 0; hitWall = i;
                    }
                }
            }
        }

        // True 3D height-bounded custom obstacles (cylinder + caps, or rotated 3D OBB with [yBot, yTop])
        for (int oi = 0; oi < nObs; ++oi) {
            vec2 op = obsPos[oi].xy;
            vec2 orad = max(vec2(0.08), obsPos[oi].zw);
            float yBot = obsHeight[oi].x;
            float yTop = obsHeight[oi].y;
            if (yTop <= yBot + 0.02) continue;
            int shape = int(obsMeta[oi].y + 0.5);
            if (shape == 0) {
                float rad = max(0.12, 0.5 * (orad.x + orad.y));
                vec2 rel = pos.xz - op;
                float a = dot(dir.xz, dir.xz);
                if (a > 1e-6) {
                    float b = dot(rel, dir.xz);
                    float c = dot(rel, rel) - rad * rad;
                    float disc = b * b - a * c;
                    if (disc >= 0.0) {
                        float t = (-b - sqrt(disc)) / a;
                        if (t > 1e-3 && t < bestT) {
                            float hy = pos.y + dir.y * t;
                            if (hy >= yBot && hy <= yTop) {
                                vec2 n2 = normalize(rel + dir.xz * t);
                                bestT = t; hitN = vec3(n2.x, 0.0, n2.y);
                                hitKind = 2; hitObs = oi;
                            }
                        }
                    }
                }
                if (abs(dir.y) > 1e-4) {
                    // Bottom cap (e.g., chandelier underside)
                    float tb = (yBot - pos.y) / dir.y;
                    if (tb > 1e-3 && tb < bestT) {
                        vec2 hp = pos.xz + dir.xz * tb - op;
                        if (dot(hp, hp) <= rad * rad) {
                            bestT = tb; hitN = vec3(0.0, -1.0, 0.0);
                            hitKind = 2; hitObs = oi;
                        }
                    }
                    // Top cap
                    float tt = (yTop - pos.y) / dir.y;
                    if (tt > 1e-3 && tt < bestT) {
                        vec2 hp = pos.xz + dir.xz * tt - op;
                        if (dot(hp, hp) <= rad * rad) {
                            bestT = tt; hitN = vec3(0.0, 1.0, 0.0);
                            hitKind = 2; hitObs = oi;
                        }
                    }
                }
            } else {
                float ang = obsMeta[oi].x;
                float ca = cos(ang), sa = sin(ang);
                vec2 rel = pos.xz - op;
                vec3 lp = vec3(rel.x * ca + rel.y * sa, pos.y, -rel.x * sa + rel.y * ca);
                vec3 ld = vec3(dir.x * ca + dir.z * sa, dir.y, -dir.x * sa + dir.z * ca);
                float tMin = -1e9, tMax = 1e9;
                vec3 ln = vec3(0.0);
                // X slab
                if (abs(ld.x) > 1e-5) {
                    float t1 = (-orad.x - lp.x) / ld.x;
                    float t2 = (orad.x - lp.x) / ld.x;
                    float sn = -1.0;
                    if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; sn = 1.0; }
                    if (t1 > tMin) { tMin = t1; ln = vec3(sn, 0.0, 0.0); }
                    tMax = min(tMax, t2);
                } else if (abs(lp.x) > orad.x) {
                    tMax = -1.0;
                }
                // Y slab [yBot, yTop]
                if (abs(ld.y) > 1e-5) {
                    float t1 = (yBot - lp.y) / ld.y;
                    float t2 = (yTop - lp.y) / ld.y;
                    float sn = -1.0;
                    if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; sn = 1.0; }
                    if (t1 > tMin) { tMin = t1; ln = vec3(0.0, sn, 0.0); }
                    tMax = min(tMax, t2);
                } else if (lp.y < yBot || lp.y > yTop) {
                    tMax = -1.0;
                }
                // Z slab
                if (abs(ld.z) > 1e-5) {
                    float t1 = (-orad.y - lp.z) / ld.z;
                    float t2 = (orad.y - lp.z) / ld.z;
                    float sn = -1.0;
                    if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; sn = 1.0; }
                    if (t1 > tMin) { tMin = t1; ln = vec3(0.0, 0.0, sn); }
                    tMax = min(tMax, t2);
                } else if (abs(lp.z) > orad.y) {
                    tMax = -1.0;
                }
                if (tMax >= tMin && tMin > 1e-3 && tMin < bestT) {
                    vec2 wn = vec2(ln.x * ca - ln.z * sa, ln.x * sa + ln.z * ca);
                    bestT = tMin; hitN = vec3(wn.x, ln.y, wn.y);
                    hitKind = 2; hitObs = oi;
                }
            }
        }

        if (bestT > 1e8) break;
        vec3 hit = pos + dir * bestT;
        hit.y = clamp(hit.y, 0.0, ceilHeightAt(hit.x, hit.z));
        distSoFar += bestT;

        float rLow = refl0.x, rHigh = refl0.y, scat = 0.14;
        if (hitKind == 3) {
            rLow = refl0.z; rHigh = refl0.w; scat = 0.12;
        } else if (hitKind == 4) {
            rLow = refl1.x; rHigh = refl1.y; scat = 0.16;
        } else if (hitKind == 0 && hitWall >= 0) {
            int mi = clamp(int(poly[hitWall].z + 0.5), 0, 6);
            rLow = sqrt(max(0.01, 1.0 - mats[mi].x));
            rHigh = sqrt(max(0.01, 1.0 - mats[mi].y));
            scat = mats[mi].z;
            bool rayEscaped = false;
            for (int k = 0; k < nOps; ++k) {
                if (int(openings[k].x + 0.5) == hitWall && bestU >= openings[k].y && bestU <= openings[k].z) {
                    float orat = clamp(openings[k].w, 0.0, 1.0);
                    int curt = opCurtain[k].x;
                    // Closed curtain blocks/absorbs; open door/window lets rays escape instead of bouncing
                    if (curt == 2) {
                        rLow = 0.85; rHigh = 0.34; scat = 0.40;
                    } else if (orat > 0.05) {
                        float openEscape = orat * (curt == 1 ? 0.55 : 1.0);
                        if (openEscape >= 0.45) {
                            rayEscaped = true;
                        } else {
                            // Partially open: attenuate reflection & pass through remaining energy
                            float keep = max(0.0, 1.0 - openEscape);
                            rLow *= keep;
                            rHigh *= keep;
                        }
                    } else {
                        float grL = 0.74, grH = 0.96;
                        if (curt == 1) { grL = 0.68; grH = 0.56; scat = 0.28; }
                        rLow = grL;
                        rHigh = grH;
                    }
                    break;
                }
            }
            if (rayEscaped) break;
        } else if (hitKind == 2 && hitObs >= 0) {
            int mi = clamp(int(obsMeta[hitObs].z + 0.5), 0, 6);
            rLow = sqrt(max(0.01, 1.0 - mats[mi].x));
            rHigh = sqrt(max(0.01, 1.0 - mats[mi].y));
            scat = max(0.18, mats[mi].z);
        }

        float rMidL = mix(rLow, rHigh, 0.33);
        float rMidH = mix(rLow, rHigh, 0.67);
        att *= (0.25 * rLow + 0.25 * rMidL + 0.25 * rMidH + 0.25 * rHigh);
        if (att < 0.03) break;

        // Stereo mic ear response & temporal ER binning
        vec3 toHit = hit - mic.xyz;
        float dMic = length(toHit);
        float totalD = distSoFar + dMic;
        float delayMs = (totalD / kSpeed) * 1000.0;
        int binIdx = int(delayMs / kBinMs);
        if (totalD > 0.2 && binIdx >= 0 && binIdx < 256) {
            vec2 dir2 = normalize(toHit.xz + vec2(1e-6, 0.0));
            float fwdDot = dot(dir2, micFwd);
            float sideDot = dot(dir2, micRight);
            float pol = micPolar(fwdDot, cfg.x);
            float airAbs = exp(-0.0065 * totalD);
            float distAtt = 1.0 / (1.0 + totalD * 0.28);
            float baseScale = (hitKind == 2) ? 1.15 : 0.92;
            float gCommon = att * airAbs * distAtt * pol * baseScale;
            float ild = 0.30 * sideDot;
            float gL = clamp(gCommon * (1.0 - ild), 0.0, 2.0);
            float gR = clamp(gCommon * (1.0 + ild), 0.0, 2.0);
            float hfAir = clamp(totalD * 0.0045, 0.0, 0.28);
            float damp = clamp((1.0 - rHigh) * 0.68 + 0.24 + scat * 0.14 + hfAir, 0.24, 0.94);
            float shL = clamp(max(0.0, sideDot) * 0.42, 0.0, 0.85);
            float shR = clamp(max(0.0, -sideDot) * 0.42, 0.0, 0.85);
            float itdMs = clamp(-0.26 * sideDot, -0.8, 0.8);

            int base = binIdx * 8;
            atomicAdd(bins[base + 0], 1u);
            atomicAdd(bins[base + 1], uint(gL * kScale + 0.5));
            atomicAdd(bins[base + 2], uint(gR * kScale + 0.5));
            atomicAdd(bins[base + 3], uint(damp * kScale + 0.5));
            atomicAdd(bins[base + 4], uint(shL * kScale + 0.5));
            atomicAdd(bins[base + 5], uint(shR * kScale + 0.5));
            atomicAdd(bins[base + 6], uint((itdMs + 1.0) * kScale + 0.5));
        }

        // Specular reflection + stochastic micro-scattering
        if (dot(dir, hitN) > 0.0) hitN = -hitN;
        dir = reflect(dir, hitN);
        float jitAz = (rand01(rng) - 0.5) * 0.9 * scat;
        float jitEl = (rand01(rng) - 0.5) * 0.5 * scat;
        float cj = cos(jitAz), sj = sin(jitAz);
        dir = normalize(vec3(dir.x * cj - dir.z * sj, dir.y + jitEl, dir.x * sj + dir.z * cj));
        pos = hit + hitN * 0.015;
    }
}
)GLSL";

        GLuint cs = glCreateShader(GL_COMPUTE_SHADER);
        glShaderSource(cs, 1, &csSrc, nullptr);
        glCompileShader(cs);
        GLint compiled = GL_FALSE;
        glGetShaderiv(cs, GL_COMPILE_STATUS, &compiled);
        if (!compiled) {
            char log[1024]{};
            glGetShaderInfoLog(cs, sizeof(log) - 1, nullptr, log);
            lastStatus_ = std::string("cs:") + std::string(log).substr(0, 48);
            __android_log_print(ANDROID_LOG_ERROR, "RemoteJSFX", "[SBX_GPU] Compute compile error: %s", log);
            glDeleteShader(cs);
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }

        program_ = glCreateProgram();
        glAttachShader(program_, cs);
        glLinkProgram(program_);
        glDeleteShader(cs);
        GLint linked = GL_FALSE;
        glGetProgramiv(program_, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[1024]{};
            glGetProgramInfoLog(program_, sizeof(log) - 1, nullptr, log);
            lastStatus_ = std::string("link:") + std::string(log).substr(0, 48);
            __android_log_print(ANDROID_LOG_ERROR, "RemoteJSFX", "[SBX_GPU] Compute link error: %s", log);
            glDeleteProgram(program_);
            program_ = 0;
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            return false;
        }

        glGenBuffers(1, &ssboScene_);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssboScene_);
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(SceneSsbo), nullptr, GL_DYNAMIC_DRAW);

        glGenBuffers(1, &ssboBins_);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssboBins_);
        glBufferData(GL_SHADER_STORAGE_BUFFER, kNumBins * 8 * sizeof(uint32_t), nullptr, GL_DYNAMIC_READ);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        ready_ = true;
        __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX", "[SBX_GPU] Compute shader ready (up to 2048 rays x 8 bounces)");
        return true;
    }

    void release() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!workerStarted_) return;
            workerStop_ = true;
            cvWork_.notify_one();
        }
        if (worker_.joinable()) worker_.join();
        workerStarted_ = false;
    }

    void releaseEglOnOwnerThread() {
        eglCurrentOnOwner_ = false;
        if (display_ != EGL_NO_DISPLAY && context_ != EGL_NO_CONTEXT) {
            if (eglMakeCurrent(display_, surface_, surface_, context_)) {
                if (ssboScene_) { glDeleteBuffers(1, &ssboScene_); ssboScene_ = 0; }
                if (ssboBins_)  { glDeleteBuffers(1, &ssboBins_);  ssboBins_  = 0; }
                if (program_)   { glDeleteProgram(program_);       program_   = 0; }
                eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            eglDestroyContext(display_, context_);
            context_ = EGL_NO_CONTEXT;
        }
        if (display_ != EGL_NO_DISPLAY && surface_ != EGL_NO_SURFACE) {
            eglDestroySurface(display_, surface_);
            surface_ = EGL_NO_SURFACE;
        }
        if (display_ != EGL_NO_DISPLAY) {
            eglTerminate(display_);
            display_ = EGL_NO_DISPLAY;
        }
        ready_ = false;
    }

    std::mutex mu_;
    std::string lastStatus_ = "idle";
    bool initAttempted_ = false;
    bool eglCurrentOnOwner_ = false;
    bool workerStarted_ = false;
    bool workerStop_ = false;
    bool jobReady_ = false;
    bool jobDone_ = false;
    bool jobOk_ = false;
    GpuParams jobParams_{};
    std::vector<BinResult> jobBins_;
    float jobGpuMs_ = 0.0f;
    uint32_t jobTotalHits_ = 0;
    std::condition_variable cvWork_;
    std::condition_variable cvDone_;
    std::thread worker_;
    bool ready_ = false;
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLSurface surface_ = EGL_NO_SURFACE;
    EGLContext context_ = EGL_NO_CONTEXT;
    GLuint program_ = 0;
    GLuint ssboScene_ = 0;
    GLuint ssboBins_ = 0;
};

} // namespace remotejsfx

#endif // __ANDROID__
