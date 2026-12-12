#pragma once
#include <string>

namespace notifier
{
    // Starts the background sender. Called on first use; calling it again does nothing.
    void init();

    // These only queue the packet and return at once. A background thread posts it, so the
    // game's thread never waits on the network.
    void notify_response(const std::string& data);
    void notify_response(std::string&& data);

    void notify_request(const std::string& data);
    void notify_request(std::string&& data);
}
