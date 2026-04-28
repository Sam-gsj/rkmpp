
#include "multi_decoder.h"
#include "Log.h"
#include "Initializers/RollingFileInitializer.h"
#include "Appenders/ColorConsoleAppender.h"
#include <csignal>
#include <atomic>
#include <random>
#include <chrono>
#include <thread>

using namespace std;

atomic<bool> g_running{true};

void signalHandler(int) { g_running = false; }

// 模拟 YOLO 推理的简单函数，直接打印随机检测结果
void simulatedYoloInference(const cv::Mat& frame, int channel_id) {
    static thread_local mt19937 gen(random_device{}());
    uniform_int_distribution<int> delay_dist(5, 15);
    this_thread::sleep_for(chrono::milliseconds(delay_dist(gen)));

    uniform_int_distribution<int> num_dist(0, 3);
    int num_boxes = num_dist(gen);

    // cout << "[YOLO] channel " << channel_id 
    //      << " | frame size: " << frame.cols << "x" << frame.rows
    //      << " | boxes: " << num_boxes << "  ";
    if (num_boxes > 0) {
        uniform_int_distribution<int> coord_dist(10, 400);
        uniform_int_distribution<int> class_dist(0, 79);
        uniform_real_distribution<float> conf_dist(0.5f, 0.99f);

        for (int i = 0; i < num_boxes; ++i) {
            int x = coord_dist(gen) % frame.cols;
            int y = coord_dist(gen) % frame.rows;
            int w = coord_dist(gen) % 200 + 20;
            int h = coord_dist(gen) % 200 + 20;
            int cls = class_dist(gen);
            float conf = conf_dist(gen);
            // cout << "[" << cls << ":" << conf << " (" << x << "," << y << "," << w << "," << h << ")] ";
        }
    }
    // cout << endl;
}

// 解码回调：接收帧并调用模拟 YOLO
void onFrame(const DecodedFrame& frame) {
    simulatedYoloInference(frame.image, frame.channel_id);
}

int main() {
    // 日志初始化（plog）
    static plog::ColorConsoleAppender<plog::TxtFormatter> consoleAppender;
    plog::init(plog::debug).addAppender(&consoleAppender);

    signal(SIGINT, signalHandler);

    MultiVideoDecoder decoder(24);
    // decoder.setMaxHardwareDecoders(24);   // 允许多达 24 路硬件解码

    const int NUM_CHANNELS = 24;
    vector<int> channel_ids;

    for (int i = 0; i < NUM_CHANNELS; ++i) {
        DecoderChannelConfig cfg;
        // 所有通道使用同一个测试文件（可替换为不同流地址）
        cfg.url = "/home/orangepi/rkmpp/input.mp4";
        // cfg.output_fps = 15.0;                // 控制每路的输出帧率，减少打印量
        int id = decoder.addChannel(cfg, onFrame);
        if (id < 0) {
            LOGE << "Failed to add channel " << i;
            continue;
        }
        channel_ids.push_back(id);
        LOGI << "Added channel " << id << " (" << cfg.url << ")";
    }

    if (channel_ids.empty()) {
        LOGE << "No channels could be started, exiting.";
        return -1;
    }

    // 主循环：打印状态并等待退出
    while (g_running) {
        auto status = decoder.getChannelsStatus();
        int running_count = 0;
        for (auto& s : status) {
            if (s.running) running_count++;
            // 打印每个通道的状态
            LOGI << "[Ch " << s.id << "] "
                << "running=" << s.running
                << " | frames=" << s.decoded_frames
                << " | fps=" << s.frame_rate
                << " | avg_decode=" << s.avg_decode_time_ms << "ms";
        }
        cout << "Active: " << running_count << "/" << channel_ids.size();
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }

    cout << "Shutting down..." << endl;
    decoder.releaseAll();
    return 0;
}