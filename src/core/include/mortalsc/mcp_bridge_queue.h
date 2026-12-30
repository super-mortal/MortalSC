#pragma once

#include "mortalsc/json_lite.h"
#include "mortalsc/mcp_bridge.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace mortalsc {

// ---------------------------------------------------------------------------
// Bridge request queue (editor side of the v0.15 MCP bridge).
//
// The pipe thread must never run a tool itself: it hands every request to a
// dedicated worker thread so it keeps reading while a call is in flight
// (notifications/cancelled reach the in-flight call immediately) and Stop()
// never waits on a handler that itself waits for the UI thread. This header
// holds that logic without any UI dependency: TimelineEditorWindow uses it
// and the unit tests drive the very same code path.
// ---------------------------------------------------------------------------

struct McpBridgeQueue {
    struct Item {
        JsonValue message;
        std::shared_ptr<std::atomic<bool>> cancel;
        McpBridgeServer::Reply reply;
    };
    std::mutex mutex;
    std::condition_variable cv;                 // signals `items`, `stop` and `done`
    std::deque<Item> items;                     // waiting requests (mutex)
    bool stop = false;                          // no new work; pending items are discarded (mutex)
    bool done = false;                          // the worker has exited (mutex)
    std::shared_ptr<std::atomic<bool>> current; // cancel flag of the item being executed (mutex)
};

// Requests stop: nothing new is executed and the cancel flag of the request
// being executed right now flips (tool calls poll it every 50 ms).
inline void StopBridgeQueue(const std::shared_ptr<McpBridgeQueue>& queue) {
    if (!queue) return;
    {
        std::lock_guard<std::mutex> lock(queue->mutex);
        queue->stop = true;
        if (queue->current) queue->current->store(true);
    }
    queue->cv.notify_all();
}

// The handler for McpBridgeServer::Start: queues every request and wakes the
// worker. Once StopBridgeQueue() was called, every further request is answered
// at once with "" (no response). The reply is ALWAYS issued outside
// queue->mutex: reply("") re-enters McpBridgeServer::Impl::DispatchNext(),
// which synchronously calls this handler again for the next queued request.
inline McpBridgeServer::Handler MakeBridgeQueueHandler(const std::shared_ptr<McpBridgeQueue>& queue) {
    return [queue](const JsonValue& message, const std::shared_ptr<std::atomic<bool>>& cancel,
                   const McpBridgeServer::Reply& reply) {
        bool stopped = false;
        {
            std::lock_guard<std::mutex> lock(queue->mutex);
            if (queue->stop) {
                stopped = true;
            } else {
                queue->items.push_back(McpBridgeQueue::Item{ message, cancel, reply });
            }
        }
        if (stopped) {
            reply("");
            return;
        }
        queue->cv.notify_one();
    };
}

// Runs `serve(message, cancel) -> response line` ("" = no response) for one
// request at a time, ALWAYS answering each one, so the server's bookkeeping
// (one in-flight request per connection) can never jam on a message that
// produced no response (e.g. a notification carrying an id). Exits when
// StopBridgeQueue() is called; the requests still waiting are then answered
// with "" without being executed. `serve` exceptions are reported through
// `onError(message)` and answered with "". `done` is set on every exit.
template <class Serve, class OnError>
void RunBridgeQueueWorker(const std::shared_ptr<McpBridgeQueue>& queue, Serve&& serve, OnError&& onError) {
    struct DoneGuard {
        std::shared_ptr<McpBridgeQueue> queue;
        ~DoneGuard() {
            {
                std::lock_guard<std::mutex> lock(queue->mutex);
                queue->done = true;
            }
            queue->cv.notify_all();
        }
    } doneGuard{ queue };
    for (;;) {
        McpBridgeQueue::Item item;
        {
            std::unique_lock<std::mutex> lock(queue->mutex);
            queue->cv.wait(lock, [&] { return queue->stop || !queue->items.empty(); });
            if (queue->stop) {
                // Every request still waiting gets its (empty) reply so the
                // server releases its in-flight slot and the connection
                // retires cleanly; nothing new is executed.
                std::deque<McpBridgeQueue::Item> dropped;
                dropped.swap(queue->items);
                queue->current.reset();
                lock.unlock();
                for (auto& d : dropped) d.reply("");
                return;
            }
            item = std::move(queue->items.front());
            queue->items.pop_front();
            queue->current = item.cancel;
        }
        std::string line;
        try {
            line = serve(item.message, item.cancel);
        } catch (const std::exception& e) {
            onError(std::string("MCP bridge handler exception: ") + e.what());
        } catch (...) {
            onError("MCP bridge handler exception: unknown");
        }
        {
            std::lock_guard<std::mutex> lock(queue->mutex);
            queue->current.reset();
        }
        item.reply(line);
    }
}

// Joins the bridge worker once it has exited; waits at most `timeout` for
// that and DETACHES the thread otherwise (the loop holds only shared state:
// the queue, the handler and the server's Impl via the reply closures, so it
// answers into a retired connection and exits without touching the window).
// Returns true when the worker was joined. Returns false when called from the
// worker thread itself (never join ourselves) or after a detach.
inline bool JoinBridgeQueueWorker(std::thread& worker, const std::shared_ptr<McpBridgeQueue>& queue,
                                  std::chrono::milliseconds timeout) {
    if (!worker.joinable()) return true;
    if (worker.get_id() == std::this_thread::get_id()) return false;
    if (queue) {
        std::unique_lock<std::mutex> lock(queue->mutex);
        if (!queue->cv.wait_for(lock, timeout, [&] { return queue->done; })) {
            worker.detach();
            return false;
        }
    }
    worker.join();
    return true;
}

} // namespace mortalsc
