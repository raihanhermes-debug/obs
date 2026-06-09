#include <jni.h>
#include <string>
#include <vector>
#include <mutex>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstring>
#include <cstdint>

#define LOG_TAG "LiveOBSNative"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static constexpr int kBitrate = 4000000;
static constexpr int kFrameRate = 30;
static constexpr int kIFrameInterval = 2;
static constexpr int kRtmpChunkSize = 128;
static constexpr uint32_t kColorFormat = 21; // OMX_COLOR_FormatYUV420SemiPlanar

struct SceneSource {
    int id;
    bool screen;
};

static uint32_t toUint32(const uint8_t* data) {
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | (uint32_t)data[3];
}

static void writeUint32BE(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back((value >> 24) & 0xFF);
    out.push_back((value >> 16) & 0xFF);
    out.push_back((value >> 8) & 0xFF);
    out.push_back(value & 0xFF);
}

static void writeUint24BE(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back((value >> 16) & 0xFF);
    out.push_back((value >> 8) & 0xFF);
    out.push_back(value & 0xFF);
}

static void writeUint16BE(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back((value >> 8) & 0xFF);
    out.push_back(value & 0xFF);
}

static void writeDoubleBE(std::vector<uint8_t>& out, double value) {
    uint64_t bits;
    static_assert(sizeof(bits) == sizeof(value), "double size mismatch");
    memcpy(&bits, &value, sizeof(bits));
    for (int i = 7; i >= 0; --i) {
        out.push_back((bits >> (i * 8)) & 0xFF);
    }
}

static double readDoubleBE(const uint8_t* data) {
    uint8_t temp[8];
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    for (int i = 0; i < 8; ++i) {
        temp[i] = data[7 - i];
    }
#else
    for (int i = 0; i < 8; ++i) {
        temp[i] = data[i];
    }
#endif
    double value;
    memcpy(&value, temp, sizeof(value));
    return value;
}

struct RTMPPublisher {
    RTMPPublisher() : socketFd(-1), streamId(0), connected(false), sequenceHeaderSent(false) {}

    bool connect(const std::string& url, const std::string& streamKey) {
        if (!parseRtmpUrl(url)) {
            LOGE("RTMP URL parse failed: %s", url.c_str());
            return false;
        }

        if (!openSocket()) {
            LOGE("RTMP socket open failed");
            return false;
        }

        if (!doHandshake()) {
            LOGE("RTMP handshake failed");
            close();
            return false;
        }

        if (!sendConnectCommand()) {
            LOGE("RTMP connect command failed");
            close();
            return false;
        }

        if (!sendCreateStreamCommand()) {
            LOGE("RTMP createStream failed");
            close();
            return false;
        }

        if (!sendPublishCommand(streamKey)) {
            LOGE("RTMP publish failed");
            close();
            return false;
        }

        connected = true;
        return true;
    }

    void close() {
        if (socketFd >= 0) {
            ::close(socketFd);
            socketFd = -1;
        }
        connected = false;
        sequenceHeaderSent = false;
        streamId = 0;
        sps.clear();
        pps.clear();
    }

    void setSpsPps(std::vector<uint8_t> spsData, std::vector<uint8_t> ppsData) {
        sps = std::move(spsData);
        pps = std::move(ppsData);
    }

    void setAudioConfig(std::vector<uint8_t> cfg) {
        audioCsd = std::move(cfg);
    }

    bool sendAudioData(const uint8_t* data, size_t size, bool sequenceHeader, uint32_t timestamp, int channels, int sampleRate) {
        if (!connected) return false;

        std::vector<uint8_t> body;
        // Sound format: AAC(10) in high nibble, sample rate 44k(3), size 16bit(1), type stereo/mono
        uint8_t soundType = (channels == 2) ? 1 : 0;
        uint8_t first = (10 << 4) | (3 << 2) | (1 << 1) | (soundType & 0x1);
        body.push_back(first);
        body.push_back(sequenceHeader ? 0x00 : 0x01);

        if (sequenceHeader) {
            body.insert(body.end(), audioCsd.begin(), audioCsd.end());
        } else {
            body.insert(body.end(), data, data + size);
        }

        return sendRtmpMessage(body.data(), body.size(), 0x08, timestamp, streamId);
    }

    bool sendVideoData(const uint8_t* data, size_t size, bool keyframe, uint32_t timestamp) {
        if (!connected) {
            return false;
        }

        if (!sequenceHeaderSent) {
            if (!sendAvcSequenceHeader()) {
                return false;
            }
        }

        std::vector<uint8_t> body;
        body.reserve(5 + size);
        body.push_back(keyframe ? 0x17 : 0x27);
        body.push_back(0x01);
        body.push_back(0x00);
        body.push_back(0x00);
        body.push_back(0x00);
        body.insert(body.end(), data, data + size);

        return sendRtmpMessage(body.data(), body.size(), 0x09, timestamp, streamId);
    }

private:
    int socketFd;
    uint32_t streamId;
    bool connected;
    bool sequenceHeaderSent;
    std::string host;
    std::string app;
    std::string tcUrl;
    std::string path;
    int port;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;

    bool parseRtmpUrl(const std::string& url) {
        if (url.rfind("rtmp://", 0) != 0) {
            return false;
        }

        size_t start = strlen("rtmp://");
        size_t slashPos = url.find('/', start);
        if (slashPos == std::string::npos) {
            return false;
        }

        std::string hostPort = url.substr(start, slashPos - start);
        size_t colonPos = hostPort.find(':');
        if (colonPos != std::string::npos) {
            host = hostPort.substr(0, colonPos);
            port = std::stoi(hostPort.substr(colonPos + 1));
        } else {
            host = hostPort;
            port = 1935;
        }

        std::string fullPath = url.substr(slashPos);
        size_t nextSlash = fullPath.find('/', 1);
        if (nextSlash == std::string::npos) {
            app = fullPath;
            path = fullPath;
        } else {
            app = fullPath.substr(0, nextSlash);
            path = fullPath;
        }
        tcUrl = std::string("rtmp://") + host + ":" + std::to_string(port) + app;
        return true;
    }

    bool openSocket() {
        struct addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* result = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &result) != 0) {
            return false;
        }

        for (struct addrinfo* rp = result; rp != nullptr; rp = rp->ai_next) {
            socketFd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
            if (socketFd < 0) {
                continue;
            }
            if (::connect(socketFd, rp->ai_addr, rp->ai_addrlen) == 0) {
                break;
            }
            ::close(socketFd);
            socketFd = -1;
        }
        freeaddrinfo(result);
        return socketFd >= 0;
    }

    bool sendRaw(const uint8_t* data, size_t size) {
        size_t sent = 0;
        while (sent < size) {
            ssize_t n = ::send(socketFd, data + sent, size - sent, 0);
            if (n <= 0) {
                return false;
            }
            sent += n;
        }
        return true;
    }

    bool doHandshake() {
        uint8_t c0c1[1537];
        c0c1[0] = 0x03;
        memset(c0c1 + 1, 0x00, 1536);
        if (!sendRaw(c0c1, sizeof(c0c1))) {
            return false;
        }

        uint8_t s0s1s2[3073];
        ssize_t readBytes = recv(socketFd, s0s1s2, sizeof(s0s1s2), MSG_WAITALL);
        if (readBytes < 1537) {
            return false;
        }
        if (s0s1s2[0] != 0x03) {
            return false;
        }

        if (!sendRaw(s0s1s2 + 1, 1536)) {
            return false;
        }
        return true;
    }

    bool sendAmf0String(std::vector<uint8_t>& out, const std::string& value) {
        out.push_back(0x02);
        writeUint16BE(out, (uint16_t)value.size());
        out.insert(out.end(), value.begin(), value.end());
        return true;
    }

    bool sendAmf0Number(std::vector<uint8_t>& out, double value) {
        out.push_back(0x00);
        writeDoubleBE(out, value);
        return true;
    }

    bool sendAmf0Null(std::vector<uint8_t>& out) {
        out.push_back(0x05);
        return true;
    }

    bool sendAmf0Object(std::vector<uint8_t>& out) {
        out.push_back(0x03);
        // app
        sendAmf0String(out, "app");
        sendAmf0String(out, app.substr(1));
        // type
        sendAmf0String(out, "type");
        sendAmf0String(out, "nonprivate");
        // tcUrl
        sendAmf0String(out, "tcUrl");
        sendAmf0String(out, tcUrl);
        // video codecs
        sendAmf0String(out, "videoCodecs");
        sendAmf0Number(out, 252);
        // audio codecs
        sendAmf0String(out, "audioCodecs");
        sendAmf0Number(out, 3575);
        // object end marker
        out.push_back(0x00);
        out.push_back(0x00);
        out.push_back(0x09);
        return true;
    }

    bool sendRtmpMessage(const uint8_t* data,
                         size_t size,
                         uint8_t messageType,
                         uint32_t timestamp,
                         uint32_t messageStreamId) {
        std::vector<uint8_t> header;
        header.reserve(1 + 11 + 4);

        header.push_back(0x00 | 4);
        writeUint24BE(header, timestamp >= 0xFFFFFF ? 0xFFFFFF : timestamp);
        writeUint24BE(header, (uint32_t)size);
        header.push_back(messageType);
        header.push_back(messageStreamId & 0xFF);
        header.push_back((messageStreamId >> 8) & 0xFF);
        header.push_back((messageStreamId >> 16) & 0xFF);
        header.push_back((messageStreamId >> 24) & 0xFF);
        if (timestamp >= 0xFFFFFF) {
            writeUint32BE(header, timestamp);
        }

        size_t firstChunkSize = std::min<size_t>(kRtmpChunkSize, size);
        if (!sendRaw(header.data(), header.size())) {
            return false;
        }
        if (!sendRaw(data, firstChunkSize)) {
            return false;
        }

        size_t offset = firstChunkSize;
        while (offset < size) {
            uint8_t continuationHeader = 0xC4;
            if (!sendRaw(&continuationHeader, 1)) {
                return false;
            }
            size_t chunkSize = std::min<size_t>(kRtmpChunkSize, size - offset);
            if (!sendRaw(data + offset, chunkSize)) {
                return false;
            }
            offset += chunkSize;
        }

        return true;
    }

    bool sendConnectCommand() {
        std::vector<uint8_t> body;
        sendAmf0String(body, "connect");
        sendAmf0Number(body, 1);
        sendAmf0Object(body);
        return sendRtmpMessage(body.data(), body.size(), 0x14, 0, 0);
    }

    bool sendCreateStreamCommand() {
        std::vector<uint8_t> body;
        sendAmf0String(body, "createStream");
        sendAmf0Number(body, 2);
        sendAmf0Null(body);
        if (!sendRtmpMessage(body.data(), body.size(), 0x14, 0, 0)) {
            return false;
        }
        return receiveCreateStreamResponse();
    }

    bool sendPublishCommand(const std::string& streamKey) {
        std::vector<uint8_t> body;
        sendAmf0String(body, "publish");
        sendAmf0Number(body, 3);
        sendAmf0Null(body);
        sendAmf0String(body, streamKey);
        sendAmf0String(body, "live");
        return sendRtmpMessage(body.data(), body.size(), 0x14, 0, 0);
    }

    bool receiveCreateStreamResponse() {
        uint8_t header[12];
        ssize_t got = recv(socketFd, header, sizeof(header), 0);
        if (got < 12) {
            return false;
        }

        uint32_t msgLen = ((uint32_t)header[4] << 16) | ((uint32_t)header[5] << 8) | header[6];
        uint8_t msgType = header[7];
        if (msgType != 0x14) {
            return false;
        }

        std::vector<uint8_t> payload(msgLen);
        ssize_t received = 0;
        while (received < (ssize_t)msgLen) {
            ssize_t n = recv(socketFd, payload.data() + received, msgLen - received, 0);
            if (n <= 0) {
                return false;
            }
            received += n;
        }

        size_t pos = 0;
        if (pos >= payload.size() || payload[pos] != 0x02) {
            return false;
        }
        pos += 1;
        if (pos + 2 > payload.size()) {
            return false;
        }
        uint16_t strLen = (payload[pos] << 8) | payload[pos + 1];
        pos += 2 + strLen;

        if (pos >= payload.size() || payload[pos] != 0x00) {
            return false;
        }
        pos += 1;
        pos += 8;
        if (pos >= payload.size()) {
            return false;
        }

        if (payload[pos] == 0x03) {
            pos += 1;
            while (pos + 3 < payload.size()) {
                if (payload[pos] == 0x00 && payload[pos + 1] == 0x00 && payload[pos + 2] == 0x09) {
                    pos += 3;
                    break;
                }
                if (pos + 2 > payload.size()) {
                    return false;
                }
                uint16_t nameLen = (payload[pos] << 8) | payload[pos + 1];
                pos += 2;
                if (pos + nameLen > payload.size()) {
                    return false;
                }
                pos += nameLen;
                if (pos >= payload.size()) {
                    return false;
                }
                uint8_t valueType = payload[pos++];
                if (valueType == 0x00) {
                    pos += 8;
                } else if (valueType == 0x02) {
                    if (pos + 2 > payload.size()) {
                        return false;
                    }
                    uint16_t valLen = (payload[pos] << 8) | payload[pos + 1];
                    pos += 2 + valLen;
                } else if (valueType == 0x05) {
                } else {
                    return false;
                }
            }
        }

        if (pos >= payload.size() || payload[pos] != 0x00) {
            return false;
        }
        pos += 1;
        if (pos + 8 > payload.size()) {
            return false;
        }
        double streamValue = readDoubleBE(payload.data() + pos);
        uint32_t streamNumber = static_cast<uint32_t>(streamValue);
        streamId = streamNumber;
        return streamId > 0;
    }

    bool sendAvcSequenceHeader() {
        if (sps.empty() || pps.empty()) {
            LOGE("SPS/PPS missing for RTMP sequence header");
            return false;
        }

        std::vector<uint8_t> body;
        body.reserve(11 + sps.size() + pps.size());
        body.push_back(0x17);
        body.push_back(0x00);
        body.push_back(0x00);
        body.push_back(0x00);
        body.push_back(0x00);
        body.push_back(0x01);
        body.push_back(sps[1]);
        body.push_back(sps[2]);
        body.push_back(sps[3]);
        body.push_back(0xFF);
        body.push_back(0xE1);
        writeUint16BE(body, (uint16_t)sps.size());
        body.insert(body.end(), sps.begin(), sps.end());
        body.push_back(0x01);
        writeUint16BE(body, (uint16_t)pps.size());
        body.insert(body.end(), pps.begin(), pps.end());

        if (!sendRtmpMessage(body.data(), body.size(), 0x09, 0, streamId)) {
            return false;
        }
        sequenceHeaderSent = true;
        return true;
    }
};

class SceneEngine {
public:
    SceneEngine() : width(0), height(0), recording(false), streaming(false), codec(nullptr), muxer(nullptr), trackId(-1), nextSourceId(1), frameCount(0), encoderConfigured(false), muxerStarted(false) {}

    void init(int w, int h) {
        std::lock_guard<std::mutex> lock(stateMutex);
        width = w;
        height = h;
        LOGI("SceneEngine initialized %dx%d", width, height);
    }

    void setCaptureResolution(int w, int h) {
        std::lock_guard<std::mutex> lock(stateMutex);
        width = w;
        height = h;
        LOGI("Capture resolution set to %dx%d", width, height);
    }

    void addCameraSource() {
        std::lock_guard<std::mutex> lock(stateMutex);
        SceneSource source{nextSourceId++, false};
        sources.push_back(source);
        LOGI("Added camera source %d", source.id);
    }

    void addScreenSource() {
        std::lock_guard<std::mutex> lock(stateMutex);
        SceneSource source{nextSourceId++, true};
        sources.push_back(source);
        LOGI("Added screen source %d", source.id);
    }

    void startRecording(const std::string& outputPath) {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (recording) {
            LOGI("Recording already active");
            return;
        }

        if (!prepareEncoder()) {
            LOGE("Failed to prepare encoder for recording");
            return;
        }

        // Prepare audio encoder with reasonable defaults; Java audio capture will push real params.
        prepareAudioEncoder(44100, 1);

        recording = true;
        this->recordingPath = outputPath;
        if (muxer) {
            AMediaMuxer_delete(muxer);
            muxer = nullptr;
        }
        muxer = AMediaMuxer_new(recordingPath.c_str(), AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        trackId = -1;
        muxerStarted = false;
        LOGI("Recording started to %s", recordingPath.c_str());
    }

    void stopRecording() {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (!recording) {
            LOGI("Recording not active");
            return;
        }

        drainEncoder(true);
        recording = false;

        if (muxer && muxerStarted) {
            AMediaMuxer_stop(muxer);
        }
        if (muxer) {
            AMediaMuxer_delete(muxer);
            muxer = nullptr;
        }

        LOGI("Recording stopped");
    }

    void startStreaming(const std::string& rtmpUrl, const std::string& streamKey) {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (streaming) {
            LOGI("Streaming already active");
            return;
        }

        if (!prepareEncoder()) {
            LOGE("Failed to prepare encoder for streaming");
            return;
        }

        // Prepare audio encoder for streaming as well
        prepareAudioEncoder(44100, 1);

        if (!publisher.connect(rtmpUrl, streamKey)) {
            LOGE("RTMP connect failed");
            return;
        }

        streaming = true;
        LOGI("Streaming started to %s", rtmpUrl.c_str());
    }

    void stopStreaming() {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (!streaming) {
            LOGI("Streaming not active");
            return;
        }
        streaming = false;
        publisher.close();
        LOGI("Streaming stopped");
    }

    void pushRawFrame(const uint8_t* yData, size_t ySize,
                      const uint8_t* uData, size_t uSize,
                      const uint8_t* vData, size_t vSize,
                      int frameWidth, int frameHeight,
                      int yRowStride,
                      int uvRowStride,
                      int uvPixelStride) {
        if (!encoderConfigured || (!recording && !streaming)) {
            return;
        }

        std::vector<uint8_t> nv12(frameWidth * frameHeight * 3 / 2);
        if (!convertYUV420ToNV12(yData, yRowStride, uData, uSize, vData, vSize,
                                uvRowStride, uvPixelStride, frameWidth, frameHeight, nv12.data())) {
            return;
        }

        ssize_t inputIndex = AMediaCodec_dequeueInputBuffer(codec, 10000);
        if (inputIndex >= 0) {
            size_t bufSize = 0;
            uint8_t* buf = AMediaCodec_getInputBuffer(codec, inputIndex, &bufSize);
            if (buf && bufSize >= nv12.size()) {
                memcpy(buf, nv12.data(), nv12.size());
                int64_t ptsUs = frameCount * 1000000LL / kFrameRate;
                AMediaCodec_queueInputBuffer(codec, inputIndex, 0, nv12.size(), ptsUs, 0);
                frameCount++;
            }
        }
        drainEncoder(false);
    }

private:
    bool prepareEncoder() {
        if (encoderConfigured) {
            return true;
        }

        if (codec) {
            AMediaCodec_delete(codec);
            codec = nullptr;
        }

        codec = AMediaCodec_createEncoderByType("video/avc");
        if (!codec) {
            LOGE("Unable to create H.264 encoder");
            return false;
        }

        AMediaFormat* format = AMediaFormat_new();
        AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, kBitrate);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, kFrameRate);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, kIFrameInterval);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormat);

        media_status_t status = AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(format);

        if (status != AMEDIA_OK) {
            LOGE("AMediaCodec_configure failed: %d", status);
            return false;
        }

        if (AMediaCodec_start(codec) != AMEDIA_OK) {
            LOGE("AMediaCodec_start failed");
            return false;
        }

        encoderConfigured = true;
        return true;
    }

    bool prepareAudioEncoder(int sampleRate, int channels) {
        if (audioEncoderConfigured) return true;

        if (audioCodec) {
            AMediaCodec_delete(audioCodec);
            audioCodec = nullptr;
        }

        audioCodec = AMediaCodec_createEncoderByType("audio/mp4a-latm");
        if (!audioCodec) {
            LOGE("Unable to create AAC encoder");
            return false;
        }

        AMediaFormat* aformat = AMediaFormat_new();
        AMediaFormat_setString(aformat, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
        AMediaFormat_setInt32(aformat, AMEDIAFORMAT_KEY_SAMPLE_RATE, sampleRate);
        AMediaFormat_setInt32(aformat, AMEDIAFORMAT_KEY_CHANNEL_COUNT, channels);
        AMediaFormat_setInt32(aformat, AMEDIAFORMAT_KEY_BIT_RATE, 128000);

        media_status_t st = AMediaCodec_configure(audioCodec, aformat, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(aformat);
        if (st != AMEDIA_OK) {
            LOGE("AMediaCodec_configure(audio) failed: %d", st);
            return false;
        }
        if (AMediaCodec_start(audioCodec) != AMEDIA_OK) {
            LOGE("AMediaCodec_start(audio) failed");
            return false;
        }

        audioSampleRate = sampleRate;
        audioChannelCount = channels;
        audioSampleCount = 0;
        audioEncoderConfigured = true;
        return true;
    }

    void tryStartMuxer() {
        if (!muxer || muxerStarted) return;
        // Add video track if pending
        if (pendingVideoFormat) {
            trackId = AMediaMuxer_addTrack(muxer, pendingVideoFormat);
            AMediaFormat_delete(pendingVideoFormat);
            pendingVideoFormat = nullptr;
        }
        // Add audio track if pending
        if (pendingAudioFormat) {
            audioTrackId = AMediaMuxer_addTrack(muxer, pendingAudioFormat);
            AMediaFormat_delete(pendingAudioFormat);
            pendingAudioFormat = nullptr;
        }
        if (trackId >= 0 || audioTrackId >= 0) {
            AMediaMuxer_start(muxer);
            muxerStarted = true;
        }
    }

    void pushAudioPCM(const uint8_t* pcmData, size_t pcmSize, int sampleRate, int channels) {
        if (!audioEncoderConfigured) {
            if (!prepareAudioEncoder(sampleRate, channels)) {
                return;
            }
        }

        ssize_t inputIndex = AMediaCodec_dequeueInputBuffer(audioCodec, 10000);
        if (inputIndex >= 0) {
            size_t bufSize = 0;
            uint8_t* buf = AMediaCodec_getInputBuffer(audioCodec, inputIndex, &bufSize);
            if (buf && bufSize >= pcmSize) {
                memcpy(buf, pcmData, pcmSize);
                int64_t ptsUs = (audioSampleCount * 1000000LL) / audioSampleRate;
                AMediaCodec_queueInputBuffer(audioCodec, inputIndex, 0, pcmSize, ptsUs, 0);
                audioSampleCount += (pcmSize / (2 * channels));
            }
        }

        // Drain audio output
        while (true) {
            AMediaCodecBufferInfo info;
            ssize_t status = AMediaCodec_dequeueOutputBuffer(audioCodec, &info, 0);
            if (status == AMEDIACODEC_INFO_TRY_AGAIN_LATER) break;
            else if (status == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* newFmt = AMediaCodec_getOutputFormat(audioCodec);
                if (recording && muxer) {
                    pendingAudioFormat = newFmt; // transfer ownership
                    tryStartMuxer();
                } else {
                    AMediaFormat_delete(newFmt);
                }
            } else if (status >= 0) {
                size_t outSize = 0;
                uint8_t* outBuf = AMediaCodec_getOutputBuffer(audioCodec, status, &outSize);
                if (outBuf && outSize > 0) {
                    if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
                        // store audio config
                        audioCsd.assign(outBuf, outBuf + outSize);
                        publisher.setAudioConfig(audioCsd);
                        // if streaming and connected, send sequence header
                        if (streaming) {
                            publisher.sendAudioData(audioCsd.data(), audioCsd.size(), true, static_cast<uint32_t>(info.presentationTimeUs / 1000), audioChannelCount, audioSampleRate);
                        }
                    } else {
                        if (recording && muxer && muxerStarted) {
                            AMediaMuxer_writeSampleData(muxer, audioTrackId, outBuf, &info);
                        }
                        if (streaming) {
                            publisher.sendAudioData(outBuf, outSize, false, static_cast<uint32_t>(info.presentationTimeUs / 1000), audioChannelCount, audioSampleRate);
                        }
                    }
                }
                AMediaCodec_releaseOutputBuffer(audioCodec, status, false);
            }
        }
    }

    bool convertYUV420ToNV12(const uint8_t* yData,
                              int yRowStride,
                              const uint8_t* uData,
                              size_t uSize,
                              const uint8_t* vData,
                              size_t vSize,
                              int uvRowStride,
                              int uvPixelStride,
                              int frameWidth,
                              int frameHeight,
                              uint8_t* outData) {
        const uint8_t* yPlane = yData;
        uint8_t* yOut = outData;

        for (int row = 0; row < frameHeight; ++row) {
            memcpy(yOut + row * frameWidth, yPlane + row * yRowStride, frameWidth);
        }

        uint8_t* uvOut = outData + frameWidth * frameHeight;
        const uint8_t* uPlane = uData;
        const uint8_t* vPlane = vData;

        for (int row = 0; row < frameHeight / 2; ++row) {
            uint8_t* uvRow = uvOut + row * frameWidth;
            const uint8_t* uRow = uPlane + row * uvRowStride;
            const uint8_t* vRow = vPlane + row * uvRowStride;
            for (int col = 0; col < frameWidth / 2; ++col) {
                uvRow[col * 2] = uRow[col * uvPixelStride];
                uvRow[col * 2 + 1] = vRow[col * uvPixelStride];
            }
        }
        return true;
    }

    void drainEncoder(bool endOfStream) {
        if (!encoderConfigured) {
            return;
        }

        if (endOfStream) {
            ssize_t inputIndex = AMediaCodec_dequeueInputBuffer(codec, 10000);
            if (inputIndex >= 0) {
                AMediaCodec_queueInputBuffer(codec, inputIndex, 0, 0, frameCount * 1000000LL / kFrameRate, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            }
        }

        while (true) {
            AMediaCodecBufferInfo info;
            ssize_t status = AMediaCodec_dequeueOutputBuffer(codec, &info, 0);
            if (status == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                break;
            } else if (status == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* newFormat = AMediaCodec_getOutputFormat(codec);
                if (recording && muxer) {
                    pendingVideoFormat = newFormat; // transfer ownership
                    tryStartMuxer();
                } else {
                    AMediaFormat_delete(newFormat);
                }
            } else if (status >= 0) {
                size_t outSize = 0;
                uint8_t* outputBuffer = AMediaCodec_getOutputBuffer(codec, status, &outSize);
                if (outputBuffer && outSize > 0) {
                    if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
                        parseSpsPps(outputBuffer, outSize);
                    } else {
                        if (recording && muxerStarted) {
                            AMediaMuxer_writeSampleData(muxer, trackId, outputBuffer, &info);
                        }
                        if (streaming) {
                            bool keyframe = (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0;
                            publisher.sendVideoData(outputBuffer, outSize, keyframe, static_cast<uint32_t>(info.presentationTimeUs / 1000));
                        }
                    }
                }
                AMediaCodec_releaseOutputBuffer(codec, status, false);
                if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
                    break;
                }
            }
        }
    }

    void parseSpsPps(const uint8_t* data, size_t size) {
        if (size < 11) {
            return;
        }
        size_t pos = 5;
        uint8_t numSps = data[pos++] & 0x1f;
        for (uint8_t i = 0; i < numSps; ++i) {
            if (pos + 2 > size) {
                return;
            }
            uint16_t length = (data[pos] << 8) | data[pos + 1];
            pos += 2;
            if (pos + length > size) {
                return;
            }
            sps.assign(data + pos, data + pos + length);
            pos += length;
        }
        if (pos + 1 > size) {
            return;
        }
        uint8_t numPps = data[pos++];
        for (uint8_t i = 0; i < numPps; ++i) {
            if (pos + 2 > size) {
                return;
            }
            uint16_t length = (data[pos] << 8) | data[pos + 1];
            pos += 2;
            if (pos + length > size) {
                return;
            }
            pps.assign(data + pos, data + pos + length);
            pos += length;
        }
        if (!sps.empty() && !pps.empty()) {
            publisher.setSpsPps(sps, pps);
        }
    }

    std::mutex stateMutex;
    int width;
    int height;
    bool recording;
    bool streaming;
    AMediaCodec* codec;
    AMediaMuxer* muxer;
    int trackId;
    std::string recordingPath;
    std::vector<SceneSource> sources;
    int nextSourceId;
    int64_t frameCount;
    bool encoderConfigured;
    bool muxerStarted;
    // Audio encoder/muxing
    AMediaCodec* audioCodec;
    int audioTrackId;
    bool audioEncoderConfigured = false;
    int audioSampleRate;
    int audioChannelCount;
    int64_t audioSampleCount;
    std::vector<uint8_t> audioCsd;
    RTMPPublisher publisher;
    AMediaFormat* pendingVideoFormat = nullptr;
    AMediaFormat* pendingAudioFormat = nullptr;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
};

static SceneEngine gEngine;

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_initEngine(JNIEnv* env, jobject thiz, jint width, jint height) {
    gEngine.init(width, height);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_setCaptureResolution(JNIEnv* env, jobject thiz, jint width, jint height) {
    gEngine.setCaptureResolution(width, height);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_addCameraSource(JNIEnv* env, jobject thiz) {
    gEngine.addCameraSource();
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_addScreenSource(JNIEnv* env, jobject thiz) {
    gEngine.addScreenSource();
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_startRecording(JNIEnv* env, jobject thiz, jstring outputPath) {
    const char* path = env->GetStringUTFChars(outputPath, nullptr);
    gEngine.startRecording(path);
    env->ReleaseStringUTFChars(outputPath, path);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_stopRecording(JNIEnv* env, jobject thiz) {
    gEngine.stopRecording();
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_startStreaming(JNIEnv* env, jobject thiz, jstring rtmpUrl, jstring streamKey) {
    const char* url = env->GetStringUTFChars(rtmpUrl, nullptr);
    const char* key = env->GetStringUTFChars(streamKey, nullptr);
    gEngine.startStreaming(url, key);
    env->ReleaseStringUTFChars(rtmpUrl, url);
    env->ReleaseStringUTFChars(streamKey, key);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_stopStreaming(JNIEnv* env, jobject thiz) {
    gEngine.stopStreaming();
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_pushVideoFrame(JNIEnv* env, jobject thiz,
                                                     jbyteArray yArray,
                                                     jbyteArray uArray,
                                                     jbyteArray vArray,
                                                     jint width,
                                                     jint height,
                                                     jint yRowStride,
                                                     jint uvRowStride,
                                                     jint uvPixelStride) {
    jbyte* yData = env->GetByteArrayElements(yArray, nullptr);
    jbyte* uData = env->GetByteArrayElements(uArray, nullptr);
    jbyte* vData = env->GetByteArrayElements(vArray, nullptr);
    jsize ySize = env->GetArrayLength(yArray);
    jsize uSize = env->GetArrayLength(uArray);
    jsize vSize = env->GetArrayLength(vArray);

    gEngine.pushRawFrame(reinterpret_cast<uint8_t*>(yData), static_cast<size_t>(ySize),
                         reinterpret_cast<uint8_t*>(uData), static_cast<size_t>(uSize),
                         reinterpret_cast<uint8_t*>(vData), static_cast<size_t>(vSize),
                         width, height,
                         yRowStride, uvRowStride, uvPixelStride);

    env->ReleaseByteArrayElements(yArray, yData, JNI_ABORT);
    env->ReleaseByteArrayElements(uArray, uData, JNI_ABORT);
    env->ReleaseByteArrayElements(vArray, vData, JNI_ABORT);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_liveobs_SceneManager_pushAudioFrame(JNIEnv* env, jobject thiz,
                                                    jbyteArray pcmArray,
                                                    jint length,
                                                    jint sampleRate,
                                                    jint channelCount) {
    jbyte* pcm = env->GetByteArrayElements(pcmArray, nullptr);
    jsize pcmSize = env->GetArrayLength(pcmArray);
    if (length > pcmSize) length = pcmSize;
    gEngine.pushAudioPCM(reinterpret_cast<uint8_t*>(pcm), static_cast<size_t>(length), sampleRate, channelCount);
    env->ReleaseByteArrayElements(pcmArray, pcm, JNI_ABORT);
}
