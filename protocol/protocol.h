#pragma once
#include <cstdint>

namespace remotejsfx {

constexpr uint32_t kMagic = 0x4A534658; // "JSFX"
constexpr int kDefaultPort = 19876;

enum class MsgType : uint16_t {
    LoadScript  = 0x01,
    ScriptInfo  = 0x81,
    SetParam    = 0x02,
    AudioReq    = 0x03,
    AudioRes    = 0x83,
    Unload      = 0x04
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
    uint16_t reserved;
};
#pragma pack(pop)

} // namespace remotejsfx
