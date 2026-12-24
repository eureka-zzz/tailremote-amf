#pragma once

#include "Encoder.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace tv {

class AmfEncoder {
public:
    AmfEncoder();
    AmfEncoder(const AmfEncoder&) = delete;
    AmfEncoder& operator=(const AmfEncoder&) = delete;
    ~AmfEncoder();

    bool open(ID3D11Device* device, int width, int height, int fps, int bitrate,
              ID3D11Device* encodeDevice, std::string* err,
              H264Profile h264Profile = H264Profile::Baseline);
    void setPacketCallback(Encoder::Packet callback);
    bool encode(ID3D11Texture2D* texture, int64_t pts, bool key,
                std::string* err = nullptr, bool isStaticSettle = false);
    bool encodeNv12(const uint8_t* nv12, int64_t pts, bool key,
                    std::string* err = nullptr, bool isStaticSettle = false);
    bool waitPending(unsigned timeoutMs, std::string* err = nullptr);
    bool drain(unsigned timeoutMs = 250, std::string* err = nullptr);
    void setBitrate(int bitrate);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tv
