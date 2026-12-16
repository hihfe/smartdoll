#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "bionic.h"
#include "dlg.h"

namespace bionic {

class Bionic {
public:
    PipeId      inbox = kNoPipe;
    Dispatcher& d;
    Ipc&        ipc;
    Timer&      tmr;
    Bio&        svc;
    std::vector<BehaviorRow> table;
    std::vector<ModeRow>     modes;
    uint8_t     mode = kModeAwake;
    TimerHandle mode_timer = 0;
    uint8_t     timer_mode = 0;
    uint32_t    degraded_mask = 0;
    PeerId      hub = 0;
    std::atomic<bool> live{true};
    std::recursive_mutex mu;

    uint64_t dropped_events = 0;
    uint64_t done_events = 0;
    uint64_t skipped_actions = 0;
    uint64_t sent_notifies = 0;
    uint64_t dropped_notifies = 0;

    Bionic(Bio&, Dispatcher&, Timer&, Ipc&);
    ~Bionic();
    Bionic(const Bionic&) = delete;
    Bionic& operator=(const Bionic&) = delete;
};

std::vector<BehaviorRow> make_default_behavior_table();
std::vector<ModeRow>     make_default_mode_table();

const BehaviorRow* lookup_behavior(const Bionic&, const Trigger&);
const BehaviorRow* lookup_behavior(const std::vector<BehaviorRow>&, const Trigger&, uint32_t mode_bit);
Event  to_event(const BionicSay&, PipeId, uint64_t now_ns);
Event  to_event(const BionicMode&, PipeId, uint64_t now_ns);
Event  to_event(const BionicModeTimer&, PipeId, uint64_t now_ns);

void on_event(Bionic&, const Event&);
void on_touch(Bionic&, const TouchPoint&);
void on_svc_state(Bionic&, const SvcStateInfo&);
void on_svc_done(Bionic&, const SvcResult&);
void on_dlg_state(Bionic&, const DlgStateInfo&);
void on_dlg_cue(Bionic&, const DlgCue&);
void on_mode_timer(Bionic&, const BionicModeTimer&);
void execute(Bionic&, const std::vector<Action>&);
void execute_action(Bionic&, const Action&);
void enter_mode(Bionic&, uint8_t);
void request_say(Bionic&, uint8_t reason, std::string text = {});

uint64_t dropped_event_count(const Bionic&);
uint64_t done_event_count(const Bionic&);
uint64_t skipped_action_count(const Bionic&);
uint64_t sent_notify_count(const Bionic&);
uint64_t dropped_notify_count(const Bionic&);
uint8_t  current_mode(const Bionic&);
uint32_t degraded_mask(const Bionic&);

}
