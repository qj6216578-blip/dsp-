#pragma once
#include <cstdint>

namespace remotejsfx {

constexpr uint32_t kMagic = 0x4A534658; // "JSFX"
constexpr uint16_t kProtocolVersion = 6;
constexpr uint8_t  kAppBuildCode = 52; // v8.40 (paired with Android versionCode)
constexpr int kDefaultPort = 19876;

// PacketHeader::flags bits
constexpr uint16_t kFlagDoublePrecision = 1u << 0; // payload samples are double (64-bit)
constexpr uint16_t kFlagOverload        = 1u << 1; // Android reports high overload risk
constexpr uint16_t kFlagSilence         = 1u << 2; // input block is silent
constexpr uint16_t kFlagSidechain       = 1u << 3; // 4 channels (spl0..spl3)
constexpr uint16_t kFlagHeavyCore       = 1u << 4; // route job to big/performance core pool
constexpr uint16_t kFlagCompressed      = 1u << 5; // legacy byte-shuffle + RLE
constexpr uint16_t kFlagCodecWavPack    = 1u << 6; // WavPack pure lossless 32-bit float (bit-exact)
constexpr uint16_t kFlagCodecOpus       = 1u << 7; // Opus RESTRICTED_LOWDELAY (monitoring / high track count)
constexpr uint16_t kFlagMeterOnly       = 1u << 8; // Master Meter / Monitor mode
constexpr uint16_t kFlagSandboxReverb   = 1u << 9; // AudioReq/AudioRes routed to SandboxReverbEngine[instance_id]
constexpr uint16_t kFlagOffline         = 1u << 10; // Offline non-realtime render (never drop/pop_front on Android)
constexpr uint16_t kFlagSidechainMono   = 1u << 11; // 3/4 sidechain is bit-exact mono (ch2 == ch3); 1 SC ch sent
constexpr uint16_t kFlagMainMono        = 1u << 12; // 1/2 main is bit-exact mono (ch0 == ch1) inside a sidechain block

constexpr int kMeterSpectrumBands = 64;
constexpr int kMeterPhaseBins = 64;
constexpr int kSandboxMaxWalls = 16;
constexpr int kSandboxMaxOpenings = 8;
constexpr int kSandboxMaxObstacles = 12;
constexpr int kMaxRackSlots = 8;
constexpr uint8_t kChainFlagBypassed = 1u << 0;
constexpr uint8_t kChainFlagSandbox  = 1u << 1;

enum class AudioCodecMode : uint8_t {
    LosslessWavPack = 0, // Default: WavPack pure lossless 32f, auto raw fallback
    OpusLowDelay    = 1, // Optional: Opus RESTRICTED_LOWDELAY 48kHz stereo w/ peak guard
    RawUncompressed = 2  // Uncompressed 32-bit float
};

enum class MsgType : uint16_t {
    LoadScript    = 0x01,
    ScriptInfo    = 0x81,
    SetParam      = 0x02,
    AudioReq      = 0x03,
    AudioRes      = 0x83,
    Unload        = 0x04,
    GoingOffline  = 0x05,
    Heartbeat     = 0x06,
    HeartbeatRes  = 0x86,
    ControlHint   = 0x07,
    LoadDepFile   = 0x08,
    AudioBatch    = 0x09, // Coalesced batch of multiple AudioReq sub-packets
    AudioBatchRes = 0x89,
    MeterFrame    = 0x0A, // One-way Master Loudness / Spectrum / Phase telemetry (PC -> Android)
    MonitorAudio  = 0x0B, // One-way phone speaker monitor audio tee (PC -> Android)
    SandboxParams = 0x0C, // Per-instance SandboxReverbEngine parameters (PC <-> Android)
    MonitorCtrl   = 0x0D, // Reverse phone-speaker monitor toggle (Android -> PC, 1 byte)
    OfflinePrepare = 0x0E, // PC -> Android: clear residual DSP/reverb tail, drain stale queue, warm up CPU
    OfflineReady   = 0x8E, // Android -> PC: offline pre-roll warmup complete
    ChainOrder     = 0x0F, // v8.2: PC -> Android single-link multi-slot Rack chain order
    AiHandshake    = 0x10  // v8.35: Dual-AI cooperative handshake & per-pool telemetry (PC <-> Android)
};

#pragma pack(push, 1)
struct PacketHeader {
    uint32_t magic;
    uint16_t msg_type;
    uint16_t flags;
    uint32_t instance_id;
    uint32_t payload_len;
};

struct LoadScriptPayloadHeader {
    double   sample_rate;
    uint32_t block_size;
    uint16_t channels;
    uint16_t reserved;
};

struct SetParamPayload {
    uint16_t slider_index;
    uint16_t reserved;
    float    value;
};

struct AudioPayloadHeader {
    uint32_t seq_id;
    uint32_t num_samples;
    uint16_t num_channels;
    uint16_t proc_ms_x100; // Android reports real block DSP time (ms * 100, clamped to 65535)
};

struct HeartbeatResPayload {
    float    cpu_load_pct;
    float    jitter_ms;
    float    thermal_headroom; // 0..1+ (1.0 = throttling imminent)
    uint8_t  big_cores;
    uint8_t  little_cores;
    uint8_t  mem_pressure;     // 0=normal, 1=moderate, 2=critical
    uint8_t  crash_flag;       // 1 if last exit was abnormal OOM/native crash
    uint32_t last_exit_reason; // ApplicationExitInfo reason code
    uint32_t active_instances; // true count of live JSFX instances on Android
    char     device_id[32];    // model/fingerprint for per-device AI profile
};

struct ControlHintPayload {
    uint8_t  adpf_enabled;      // 0=off, 1=on
    uint8_t  sustained_perf;    // 0=off, 1=on
    uint8_t  core_class;        // 0=auto, 1=big, 2=little
    uint8_t  is_offline_render; // 1=non-realtime render boost
};

struct LoadDepFileHeader {
    uint16_t rel_path_len;
    uint16_t reserved;
    uint32_t data_len;
};

// v8.2: Single-instance multi-slot Rack chain (1x USB bandwidth, in-RAM sequential DSP)
struct ChainSlotEntry {
    uint32_t instance_id;
    uint8_t  flags; // kChainFlagBypassed | kChainFlagSandbox
    uint8_t  pad[3];
};

struct ChainOrderHeader {
    uint32_t head_instance_id;
    uint32_t slot_count;
};

// v8.35: Phone AI <-> PC AI cooperative handshake & per-pool core telemetry (32 bytes packed)
// advice: 0=HOLD, 1=EXPAND_ANY, 2=EXPAND_BIG, 3=EXPAND_LITTLE, 4=SHED_HEAVY
struct AiHandshakePayload {
    uint8_t  role;                 // 0 = Phone -> PC report, 1 = PC -> Phone policy hint
    uint8_t  advice;               // Phone local verdict (0..4)
    uint8_t  flags;                // bit0: adpf_active, bit1: battery_exempt, bit2: mixing_efficiency_mode
    uint8_t  big_track_count;      // tracks currently assigned to big pool
    uint8_t  little_track_count;   // tracks currently assigned to little pool
    uint8_t  rebalance_count_lo;   // low 8 bits of local dynamic core migrations
    uint8_t  build_code;           // v8.37: app build code for paired version-mismatch detection
    uint8_t  flags2;               // v8.37: bit0..1=conf(0..3), bit2=risk_veto, bit3=warm_resume, bit4..7=action
    float    big_load_pct;         // measured big-core pool DSP load %
    float    little_load_pct;      // measured little-core pool DSP load %
    float    big_headroom_pct;     // estimated safe headroom left on big pool %
    float    little_headroom_pct;  // estimated safe headroom left on little pool %
    float    safe_ceiling_pct;     // consensus safe ceiling %
    float    heaviest_track_pct;   // single heaviest serial track/chain % of block deadline
};

// Lightweight Master Meter telemetry (~560 bytes/frame @ ~25 Hz = ~14 KB/s one-way)
struct MeterFramePayload {
    float    momentary_lufs;   // BS.1770 400ms
    float    short_term_lufs;  // BS.1770 3s
    float    integrated_lufs;  // Gated integrated
    float    lra_lu;           // Loudness range estimate
    float    true_peak_l_db;   // Oversampled peak L (dBTP approx)
    float    true_peak_r_db;   // Oversampled peak R (dBTP approx)
    float    rms_l_db;
    float    rms_r_db;
    float    rms_m_db;         // L+R mono sum RMS
    float    phase_corr;       // -1.0 (anti-phase) .. +1.0 (in-phase)
    float    stereo_width;     // 0.0 (mono) .. 1.0 (wide)
    float    sample_rate;
    uint32_t flags;            // bit 0: monitor_enabled, bit 1: vocal_blend_valid, bit 2: phase_lr_valid
    float    spectrum_avg[kMeterSpectrumBands]; // 20Hz..20kHz log-spaced dBFS (-90..+6)
    float    spectrum_max[kMeterSpectrumBands]; // Peak hold / max L+R per band
    float    phase_bins[kMeterPhaseBins];       // Real sample-level polar histogram -90..+90 deg (dBFS)
    float    vocal_delta_db;   // Auto-aggregated Vocal - Backing dB difference
    uint32_t vocal_active;     // 1 when auto-detected vocal track(s) actively singing above gate
    float    phase_lr_db[kMeterSpectrumBands];  // v8.6: Per-band L-R balance dB (-72..+72, >0=LEFT, <0=RIGHT)
};

struct SandboxParamsPayload {
    float    width;
    float    depth;
    float    height;
    float    src_x;
    float    src_z;
    float    src_y;
    float    src_width;
    float    mic_x;
    float    mic_z;
    float    mic_y;
    float    mic_yaw;
    float    clutter;
    float    wet;
    float    dry;
    uint8_t  source_mode; // 0=Mono, 1=Stereo L/R
    uint8_t  mic_mode;    // 0=Binaural, 1=ORTF, 2=AB, 3=XY, 4=MS, 5=Mono
    uint8_t  wall_mat;
    uint8_t  floor_mat;
    uint8_t  ceil_mat;
    uint8_t  ceil_shape;  // 0=Flat, 1=Gable, 2=Vault
    uint8_t  enabled;     // 1=active on phone, 0=unload/bypass
    uint8_t  quality_mode;// 0=ECO (<20%/track), 1=Ultra (full power)
    uint8_t  poly_count;  // 3..16 (0 = default 4-corner rect)
    float    poly_x[kSandboxMaxWalls];  // normalized inside width (-0.45..1.45)
    float    poly_z[kSandboxMaxWalls];  // normalized inside depth (-0.45..1.45)
    float    src_yaw;     // radians, 0 = pointing toward +Z (downward toward mic)

    // v7 CAD extensions: per-wall materials, wall openings, multi-shape obstacles
    uint8_t  wall_mats[kSandboxMaxWalls];          // 0..6 material idx per wall edge
    uint8_t  opening_count;                        // 0..8
    uint8_t  opening_wall[kSandboxMaxOpenings];
    uint8_t  opening_type[kSandboxMaxOpenings];    // 0=window, 1=sliding glass door, 2=open doorway
    uint8_t  opening_curtain[kSandboxMaxOpenings]; // 0=none, 1=half, 2=closed
    float    opening_t0[kSandboxMaxOpenings];
    float    opening_t1[kSandboxMaxOpenings];
    float    opening_open[kSandboxMaxOpenings];    // 0..1 open ratio

    uint8_t  obs_count;                            // 0..12
    uint8_t  obs_shape[kSandboxMaxObstacles];      // 0=circle, 1=rect, 2=triangle
    uint8_t  obs_mat[kSandboxMaxObstacles];        // low 4 bits: mat idx; bit6 (0x40)=hasClutter; bit7 (0x80)=isCeil
    float    obs_x[kSandboxMaxObstacles];          // meters
    float    obs_z[kSandboxMaxObstacles];          // meters
    float    obs_rx[kSandboxMaxObstacles];         // half-width meters
    float    obs_rz[kSandboxMaxObstacles];         // half-depth meters
    float    obs_angle[kSandboxMaxObstacles];      // radians
};
#pragma pack(pop)

} // namespace remotejsfx
