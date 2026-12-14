// httplib waits on sockets with select() unless this is defined, and select() can't take a socket
// numbered FD_SETSIZE (1024) or higher: httplib then fails the connection at once. The game often
// has more than 1024 files open, so without poll() posts were lost silently.
#define CPPHTTPLIB_USE_POLL

#include <string>
#include <exception>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <httplib.h>
#include "stdinclude.hpp"
#include "log.h"

#include "config/config.hpp"
#include "string_utils.hpp"

namespace notifier
{
    namespace
    {
        struct Packet
        {
            const char* path;
            string body;
            uint64_t seq;
        };

        // Packets wait here while the receiver is unreachable. Past this size the oldest are dropped.
        constexpr size_t max_queued_bytes = 32 * 1024 * 1024;

        std::mutex queue_mutex;
        std::condition_variable queue_cv;
        std::deque<Packet> queue;
        size_t queued_bytes = 0;
        uint64_t next_seq = 0;

        // The process that started the sender. A fork() of the game has no sender thread, so the
        // child skips sending rather than queueing forever (or locking a mutex copied mid-use).
        std::atomic<pid_t> owner_pid{0};

        void report_error(const char* what, uint64_t seq)
        {
            if (config::msgpack_notifier_print_error)
            {
                cout << "Unexpected error from notifier: " << what << " (packet " << seq << ")" << endl;
                LOGW("notifier: %s (packet %llu)", what, static_cast<unsigned long long>(seq));
            }
        }

        // Drops the oldest packets until the queue fits. Call with queue_mutex held.
        void trim_queue()
        {
            while (queued_bytes > max_queued_bytes && queue.size() > 1)
            {
                report_error("queue full, dropped oldest packet", queue.front().seq);
                queued_bytes -= queue.front().body.size();
                queue.pop_front();
            }
        }

        void sender()
        {
            httplib::Client client(il2cpp_u8(config::msgpack_notifier_host));
            client.set_connection_timeout(
                std::chrono::milliseconds(config::msgpack_notifier_connection_timeout_ms));
            client.set_keep_alive(true);

            auto backoff = std::chrono::milliseconds(0);
            for (;;)
            {
                Packet packet;
                {
                    std::unique_lock lock(queue_mutex);
                    queue_cv.wait(lock, [] { return !queue.empty(); });
                    packet = std::move(queue.front());
                    queue.pop_front();
                    queued_bytes -= packet.body.size();
                }

                httplib::Headers headers = {
                    {"X-Notifier-Seq", std::to_string(packet.seq)},
                };
                string failure;
                try
                {
                    auto res = client.Post(packet.path, headers, packet.body, "application/x-msgpack");
                    if (res)
                    {
                        // Any HTTP answer means the receiver has the packet; only transport errors retry.
                        backoff = std::chrono::milliseconds(0);
                        continue;
                    }
                    failure = httplib::to_string(res.error());
                }
                catch (...)
                {
                    // An exception escaping this thread would terminate the game.
                    failure = "exception while posting";
                }

                report_error(failure.c_str(), packet.seq);
                {
                    // Put it back at the front, so packets still arrive in order.
                    std::lock_guard lock(queue_mutex);
                    queued_bytes += packet.body.size();
                    queue.push_front(std::move(packet));
                    trim_queue();
                }
                backoff = std::clamp(backoff * 2, std::chrono::milliseconds(250), std::chrono::milliseconds(5000));
                std::this_thread::sleep_for(backoff);
            }
        }

        bool ensure_sender()
        {
            const pid_t self = getpid();
            pid_t owner = owner_pid.load();
            if (owner == self)
            {
                return true;
            }
            if (owner != 0 || !owner_pid.compare_exchange_strong(owner, self))
            {
                return owner_pid.load() == self;
            }
            std::thread(sender).detach();
            return true;
        }

        void enqueue(const char* path, string&& data)
        {
            if (!ensure_sender())
            {
                return;
            }
            {
                std::lock_guard lock(queue_mutex);
                queued_bytes += data.size();
                queue.push_back({path, std::move(data), next_seq++});
                trim_queue();
            }
            queue_cv.notify_one();
        }
    }

    void init()
    {
        ensure_sender();
    }

    void notify_response(const string& data)
    {
        enqueue("/notify/response", string(data));
    }

    void notify_response(string&& data)
    {
        enqueue("/notify/response", std::move(data));
    }

    void notify_request(const string& data)
    {
        enqueue("/notify/request", string(data));
    }

    void notify_request(string&& data)
    {
        enqueue("/notify/request", std::move(data));
    }
}
