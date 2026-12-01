#include "stio_events.h"

#include <nlohmann/json.hpp>

#include "dev.h"

namespace doll::app {

std::optional<std::string> encode_stio_event(const Event& ev) {
    nlohmann::json body;
    body["op"] = "device_event";
    body["dst"] = "dialog";

    if (ev.type == kTypeAudioPlayed) {
        const auto* ack = std::any_cast<StreamBlockAck>(&ev.payload);
        if (ack == nullptr) return std::nullopt;
        body["ev"] = 411;
        body["dev"] = ack->dev;
        body["seq"] = ack->seq;
        body["t"] = ack->t_ns;
        return body.dump();
    }
    if (ev.type == kTypeStreamXrun) {
        const auto* health = std::any_cast<StreamHealth>(&ev.payload);
        if (health == nullptr) return std::nullopt;
        body["ev"] = 412;
        body["dev"] = health->dev;
        body["xruns"] = health->xruns;
        body["t"] = health->t_ns;
        return body.dump();
    }
    return std::nullopt;
}

}  // namespace doll::app
