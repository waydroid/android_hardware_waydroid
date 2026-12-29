#pragma once

#include <map>
#include <memory>
#include <set>
#include <poll.h>
#include <string>
#include <vector>
#include <wayland-client.h>

struct CardInput;

namespace clipboard {

void start(int wake);
void pollTransfers(std::vector<pollfd>& fds, int& timeout);
void dispatch(const pollfd* fds);

struct Format {
    std::string mime;
    std::shared_ptr<const std::string> data;
};
using Clip = std::vector<Format>;

// Returns a memfd that the caller owns, or -1.
int writeFile(const std::string& data);

struct Device {
    wl_data_device_manager* manager = nullptr;
    wl_data_device* device = nullptr;
    wl_data_source* source = nullptr;
    std::map<wl_data_offer*, std::set<std::string>> offers;
    Clip clip;
    wl_data_source* dragSource = nullptr;
    Clip dragClip;
    // The app window of this connection, for drops from the host.
    const CardInput* input = nullptr;
    wl_data_offer* dragged = nullptr;
    int dragX = 0, dragY = 0;
    // Expires with the connection, while a dropped clip may still be read.
    std::shared_ptr<Device*> self;

    void watch(wl_seat*);
    void publish(uint32_t serial);
    // Hands a running Android drag to the host. False if there is none.
    bool startDrag(wl_surface*, uint32_t serial);
    void disconnect();
};

}  // namespace clipboard
