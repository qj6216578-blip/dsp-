#pragma once
#include <cstdint>

namespace remotejsfx {

constexpr uint32_t kMagic = 0x4A534658; // "JSFX"
constexpr uint16_t kProtocolVersion = 5;
constexpr int kDefaultPort = 19876;

// PacketHeader::flags bits
constexpr uint16_t kFlagDoublePrecision = 1u << 0; // payload samples are double (64-bit)
constexpr uint16_t kFlagOverload        = 1u << 1; // Android reports high overload risk
constexpr uint16_t kFlagSilence         = 1u << 2; // input block is silent
constexpr uint16_t kFlagSidechain       = 1u << 3; // 4 channels (spl0..spl3)
constexpr uint16_t kFlagHeavyCore       = 1u << 4; // route job to big/performance core pool
constexpr uint16_t kFlagCompressed      = 1u << 5; // sample payload is bit-exact shuffled+LZ compressed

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
    AudioBatchRes = 0x89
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
#pragma pack(pop)

} // namespace remotejsfx
