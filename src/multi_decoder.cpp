#include "multi_decoder.h"
#include "Log.h"
#include <chrono>
#include <algorithm>

using namespace std;
using namespace std::chrono;

// ==================== DecoderChannel 实现 ====================

DecoderChannel::DecoderChannel(int id, const DecoderChannelConfig& cfg, 
                               FrameCallback cb, PaddlePool::ThreadPool* pool)
    : id_(id), config_(cfg), callback_(std::move(cb)), thread_pool_(pool)
{
}

DecoderChannel::~DecoderChannel() {
    stop();
}

bool DecoderChannel::start() {
    if (running_) return true;

    // 创建解封装器
    demuxer_ = FFHDDemuxer::create_ffmpeg_demuxer(config_.url, true);
    if (!demuxer_) {
        LOGE << "Channel " << id_ << ": create demuxer failed for " << config_.url;
        return false;
    }

    // 创建硬件解码器
    int width = demuxer_->get_width();
    int height = demuxer_->get_height();
    int fps = demuxer_->get_fps();
    decoder_ = FFHD_DECODER::create_mpp_decoder(width, height, fps, 
                                                demuxer_->get_video_codec());
    if (!decoder_) {
        LOGE << "Channel " << id_ << ": create MPP decoder failed";
        demuxer_.reset();
        return false;
    }

    LOGI << "Channel " << id_ << " started: " << width << "x" << height << " @ " << fps;

    running_ = true;
    
    // 使用线程池提交任务
    if (thread_pool_) {
        decode_future_ = thread_pool_->commit([this]() {
            decodeLoop();
        });
    } else {
        // 降级方案：如果没有传入线程池，使用 std::async
        decode_future_ = std::async(std::launch::async, [this]() {
            decodeLoop();
        });
    }
    
    return true;
}

void DecoderChannel::stop() {
    if (!running_) return;
    running_ = false;

    // 唤醒可能阻塞的线程
    {
        lock_guard<mutex> lk(queue_mutex_);
        queue_cv_.notify_all();
    }

    // 等待任务完成
    if (decode_future_.valid()) {
        decode_future_.wait();
    }

    demuxer_.reset();
    decoder_.reset();
}

double DecoderChannel::currentFrameRate() const {
    lock_guard<mutex> lk(stats_mutex_);
    if (decode_time_history_.size() < 2) return 0.0;
    double duration = decode_time_history_.back() - decode_time_history_.front();
    if (duration <= 0.0) return 0.0;
    return (decode_time_history_.size() - 1) / duration * 1000.0;
}

void DecoderChannel::processFrame(const cv::Mat& nv12, int64_t pts) {
    DecodedFrame frame;
    frame.channel_id = id_;
    frame.pts = pts;
    frame.receive_time_ms = duration_cast<milliseconds>(
        system_clock::now().time_since_epoch()).count();

    // NV12 转 BGR
    cv::cvtColor(nv12, frame.image, cv::COLOR_YUV2BGR_NV12);

    // 输出尺寸调整（如果配置了）
    if (config_.output_width > 0 && config_.output_height > 0) {
        cv::resize(frame.image, frame.image,
                   cv::Size(config_.output_width, config_.output_height));
    }

    // 回调
    if (callback_) {
        callback_(frame);
    }

    // 更新统计
    frame_count_++;
    auto now_ms = duration_cast<milliseconds>(
        system_clock::now().time_since_epoch()).count();
    double decode_time = static_cast<double>(now_ms - frame.receive_time_ms);
    {
        lock_guard<mutex> lk(stats_mutex_);
        decode_time_history_.push_back(now_ms);
        if (decode_time_history_.size() > kHistorySize) {
            decode_time_history_.pop_front();
        }
        const double alpha = 0.1;
        avg_decode_time_ = avg_decode_time_ * (1.0 - alpha) + decode_time * alpha;
    }

    // 帧率控制（如果配置了 output_fps）
    if (config_.output_fps > 0.0) {
        auto now = steady_clock::now();
        auto expected_interval = microseconds(static_cast<int64_t>(1e6 / config_.output_fps));
        auto elapsed = duration_cast<microseconds>(now - last_frame_time_);
        if (elapsed < expected_interval) {
            this_thread::sleep_for(expected_interval - elapsed);
        }
        last_frame_time_ = now;
    }
}

void DecoderChannel::decodeLoop() {
    // 送入 extradata
    uint8_t* extra_data = nullptr;
    int extra_size = 0;
    demuxer_->get_extra_data(&extra_data, &extra_size);
    if (extra_size > 0) {
        vector<cv::Mat> dummy;
        decoder_->Decode(extra_data, extra_size, dummy);
    }

    while (running_) {
        uint8_t* packet_data = nullptr;
        int packet_size = 0;
        int64_t pts = 0;

        // 解封装
        int ret = demuxer_->demux(&packet_data, &packet_size, &pts);
        if (ret < 0 && running_) {
            LOGW << "Channel " << id_ << ": demux error, trying to reconnect or exit";
            break;
        }
        if (packet_size <= 0) {
            LOGI << "Channel " << id_ << ": EOF reached";
            break;
        }

        // 硬件解码
        vector<cv::Mat> out_frames;
        decoder_->Decode(packet_data, packet_size, out_frames);

        // 处理解码出的每一帧
        for (auto& nv12 : out_frames) {
            if (!running_) break;
            processFrame(nv12, pts);
        }
    }

    LOGI << "Channel " << id_ << " decode loop exited";
}

// ==================== MultiVideoDecoder 实现 ====================

MultiVideoDecoder::MultiVideoDecoder(int thread_pool_size) {
    thread_pool_ = std::make_unique<PaddlePool::ThreadPool>(thread_pool_size);
    max_hw_decoders_ = thread_pool_size;
}

MultiVideoDecoder::~MultiVideoDecoder() {
    releaseAll();
}

void MultiVideoDecoder::setMaxHardwareDecoders(int max) {
    max_hw_decoders_ = max;
}

int MultiVideoDecoder::addChannel(const DecoderChannelConfig& config,
                                  FrameCallback callback) {
    lock_guard<mutex> lk(mutex_);

    int new_id = next_id_++;
    auto internal = make_shared<InternalChannel>();
    internal->id = new_id;
    internal->config = config;
    internal->callback = callback;

    // 如果已达到硬件解码器上限，先放入等待队列
    if (active_hw_decoders_ >= max_hw_decoders_) {
        LOGI << "Max hardware decoders reached, queuing channel " << new_id;
        internal->paused = true;
        channels_[new_id] = internal;
        pending_queue_.push(new_id);
        return new_id;
    }

    // 传入线程池指针
    auto channel = make_shared<DecoderChannel>(new_id, config, callback, thread_pool_.get());
    if (!channel->start()) {
        return -1;
    }

    internal->channel = channel;
    channels_[new_id] = internal;
    active_hw_decoders_++;
    return new_id;
}

bool MultiVideoDecoder::removeChannel(int channel_id) {
    shared_ptr<InternalChannel> internal;
    {
        lock_guard<mutex> lk(mutex_);
        auto it = channels_.find(channel_id);
        if (it == channels_.end()) return false;
        internal = it->second;
        channels_.erase(it);

        if (!internal->channel) {
            queue<int> newq;
            while (!pending_queue_.empty()) {
                int id = pending_queue_.front();
                pending_queue_.pop();
                if (id != channel_id) newq.push(id);
            }
            pending_queue_ = newq;
            return true;
        }
    }

    if (internal->channel) {
        internal->channel->stop();
        active_hw_decoders_--;
    }

    scheduleNextChannel();
    return true;
}

void MultiVideoDecoder::pauseChannel(int channel_id) {
    lock_guard<mutex> lk(mutex_);
    auto it = channels_.find(channel_id);
    if (it != channels_.end()) {
        it->second->paused = true;
        if (it->second->channel) {
            it->second->channel->stop();
            active_hw_decoders_--;
        }
    }
}

void MultiVideoDecoder::resumeChannel(int channel_id) {
    lock_guard<mutex> lk(mutex_);
    auto it = channels_.find(channel_id);
    if (it == channels_.end() || !it->second->paused) return;
    it->second->paused = false;

    if (active_hw_decoders_ < max_hw_decoders_) {
        it->second->channel = make_shared<DecoderChannel>(
            channel_id, it->second->config, it->second->callback, thread_pool_.get());
        if (it->second->channel->start()) {
            active_hw_decoders_++;
        } else {
            it->second->channel.reset();
        }
    } else {
        pending_queue_.push(channel_id);
    }
}

vector<ChannelStatus> MultiVideoDecoder::getChannelsStatus() const {
    lock_guard<mutex> lk(mutex_);
    vector<ChannelStatus> status;
    for (auto& [id, internal] : channels_) {
        ChannelStatus s;
        s.id = id;
        s.url = internal->config.url;
        if (internal->channel) {
            s.running = internal->channel->isRunning();
            s.decoded_frames = internal->channel->decodedFrames();
            s.avg_decode_time_ms = internal->channel->averageDecodeTime();
            s.frame_rate = internal->channel->currentFrameRate();
        } else {
            s.running = false;
            s.decoded_frames = 0;
            s.avg_decode_time_ms = 0.0;
            s.frame_rate = 0.0;
        }
        status.push_back(s);
    }
    return status;
}

void MultiVideoDecoder::releaseAll() {
    shutting_down_ = true;
    lock_guard<mutex> lk(mutex_);
    for (auto& [id, internal] : channels_) {
        if (internal->channel) {
            internal->channel->stop();
            internal->channel.reset();
        }
    }
    channels_.clear();
    active_hw_decoders_ = 0;
    while (!pending_queue_.empty()) pending_queue_.pop();
    shutting_down_ = false;
    
    // 线程池在析构时会自动清理
}

void MultiVideoDecoder::scheduleNextChannel() {
    lock_guard<mutex> lk(mutex_);
    if (shutting_down_) return;

    while (!pending_queue_.empty() && active_hw_decoders_ < max_hw_decoders_) {
        int next_id = pending_queue_.front();
        pending_queue_.pop();
        auto it = channels_.find(next_id);
        if (it == channels_.end() || !it->second->paused) continue;

        auto internal = it->second;
        internal->channel = make_shared<DecoderChannel>(
            next_id, internal->config, internal->callback, thread_pool_.get());
        if (internal->channel->start()) {
            active_hw_decoders_++;
            internal->paused = false;
        } else {
            LOGE << "Failed to start queued channel " << next_id;
            internal->channel.reset();
        }
    }
}