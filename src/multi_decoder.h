#ifndef MULTI_VIDEO_DECODER_H
#define MULTI_VIDEO_DECODER_H

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <map>
#include <queue>
#include <future>
#include <chrono>

#include "ffmpeg_demuxer.hpp"
#include "mpp_decoder.h"
#include "opencv2/opencv.hpp"
#include "thread_pool.h"  // 你的 PaddlePool::ThreadPool

using DemuxerPtr = std::shared_ptr<FFHDDemuxer::FFmpegDemuxer>;
using DecoderPtr = std::shared_ptr<FFHD_DECODER::mpp_decoder>;   

// 解码通道配置
struct DecoderChannelConfig {
    std::string url;
    bool use_hardware = true;
    int output_width = 0;
    int output_height = 0;
    double output_fps = 0.0;
    int max_frame_queue_size = 5;
    bool drop_on_full = false;
};

// 解码后的帧
struct DecodedFrame {
    int channel_id = -1;
    int64_t pts = 0;
    cv::Mat image;
    int64_t receive_time_ms = 0;
};

using FrameCallback = std::function<void(const DecodedFrame& frame)>;

// 通道运行状态
struct ChannelStatus {
    int id;
    std::string url;
    bool running;
    int64_t decoded_frames;
    double avg_decode_time_ms;
    double frame_rate;
};

// 单路解码通道
class DecoderChannel {
public:
    DecoderChannel(int id, const DecoderChannelConfig& cfg, 
                   FrameCallback cb, PaddlePool::ThreadPool* pool = nullptr);
    ~DecoderChannel();

    bool start();
    void stop();
    bool isRunning() const { return running_; }

    int64_t decodedFrames() const { return frame_count_; }
    double averageDecodeTime() const { return avg_decode_time_; }
    double currentFrameRate() const;

    std::string url() const { return config_.url; }
    int id() const { return id_; }

private:
    void decodeLoop();
    void processFrame(const cv::Mat& nv12, int64_t pts);

    int id_;
    DecoderChannelConfig config_;
    FrameCallback callback_;
    DemuxerPtr demuxer_;
    DecoderPtr decoder_;
    
    PaddlePool::ThreadPool* thread_pool_;  // 线程池指针（不持有所有权）
    std::future<void> decode_future_;       // 线程池任务句柄
    
    std::atomic<bool> running_{false};

    // 统计信息
    std::atomic<int64_t> frame_count_{0};
    mutable std::mutex stats_mutex_;
    std::deque<double> decode_time_history_;
    double avg_decode_time_ = 0.0;
    static constexpr int kHistorySize = 30;

    // 内部队列
    std::queue<DecodedFrame> frame_queue_;
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    
    // 帧率控制
    std::chrono::steady_clock::time_point last_frame_time_{};
};

// 多路视频解码管理器
class MultiVideoDecoder {
public:
    MultiVideoDecoder(int thread_pool_size = 24);
    ~MultiVideoDecoder();

    int addChannel(const DecoderChannelConfig& config, FrameCallback callback);
    bool removeChannel(int channel_id);
    void pauseChannel(int channel_id);
    void resumeChannel(int channel_id);
    std::vector<ChannelStatus> getChannelsStatus() const;
    void releaseAll();
    void setMaxHardwareDecoders(int max);

private:
    void scheduleNextChannel();

    struct InternalChannel {
        int id;
        std::shared_ptr<DecoderChannel> channel;
        DecoderChannelConfig config;
        FrameCallback callback;
        bool paused = false;
    };

    mutable std::mutex mutex_;
    std::map<int, std::shared_ptr<InternalChannel>> channels_;
    int next_id_{0};
    std::atomic<int> active_hw_decoders_{0};
    int max_hw_decoders_{4};
    std::queue<int> pending_queue_;
    bool shutting_down_{false};
    
    std::unique_ptr<PaddlePool::ThreadPool> thread_pool_;  // 共享线程池
};

#endif