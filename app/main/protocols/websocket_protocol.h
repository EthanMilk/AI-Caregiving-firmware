#ifndef _WEBSOCKET_PROTOCOL_H_
#define _WEBSOCKET_PROTOCOL_H_

#include <atomic>
#include "protocol.h"

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <web_socket.h>

#define WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT (1 << 0)
#define WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT (1 << 1)

class WebsocketProtocol : public Protocol {
public:
    explicit WebsocketProtocol(std::string auth_ota_url = {});
    ~WebsocketProtocol();

    bool Start() override;
    bool UsesShortFrames() const override { return short_frames_.load(); }
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;

private:
    enum class ChannelState { kClosed, kConnecting, kOpen };
    std::atomic<uint32_t> connection_generation_{0};
    std::atomic<ChannelState> channel_state_{ChannelState::kClosed};
    EventGroupHandle_t event_group_handle_;
    std::shared_ptr<WebSocket> websocket_;
    std::string auth_ota_url_;
    int version_ = 1;
    std::atomic<bool> short_frames_{false};

    void ParseServerHello(const cJSON* root);
    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
};

#endif
