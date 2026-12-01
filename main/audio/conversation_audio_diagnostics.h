#pragma once

#include <cstdint>
#include <functional>

// 由 AudioService 的队列锁保护；只保存计数，音频任务不逐包分配或写日志。
class ConversationAudioDiagnostics {
public:
    struct Summary {
        uint32_t round = 0;
        uint64_t channel = 0, interaction = 0;
        uint32_t generation_first = 0, generation_last = 0;
        uint32_t received = 0, before_start = 0, state_rejected = 0, stale_rejected = 0;
        uint32_t enqueued = 0, queue_rejected = 0, resets = 0;
        uint32_t cleared_decode = 0, cleared_pcm = 0;
        uint32_t decoded = 0, decode_failed = 0, empty_pcm = 0, decode_discarded = 0;
        uint32_t pcm_queued = 0, write_ok = 0, write_failed = 0, write_unchecked = 0;
        uint32_t pending = 0;
        bool started = false, closed = false, reported = false;
        const char* reason = "";
    };

    // 回调只可提交零等待日志，不可查询 AudioService 或重入本统计器。
    std::function<void(const Summary&)> on_summary;

    uint32_t Start(uint64_t channel, uint64_t interaction, uint32_t generation) {
        auto* round = Current(channel, interaction);
        if (round && round->started) {
            Close(round->round, "next_start");
            round = nullptr;
        }
        if (!round) {
            round = &Allocate(channel, interaction, generation);
        }
        round->started = true;
        return round->round;
    }

    uint32_t Receive(uint64_t channel, uint64_t interaction, uint32_t generation, bool current,
                     bool speaking) {
        auto* round = Current(channel, interaction);
        if (!current) {
            // 过期包不能借用当前 interaction；只计入仍保留的原 channel。
            for (auto& slot : rounds_) {
                if (slot.round && !slot.reported && slot.channel == channel) {
                    ++slot.received;
                    ++slot.stale_rejected;
                    break;
                }
            }
            return 0;
        }
        if (!round) {
            round = &Allocate(channel, interaction, generation);
        }
        ++round->received;
        if (!round->started) {
            ++round->before_start;
        }
        if (!speaking) {
            ++round->state_rejected;
            return 0;
        }
        ++round->pending;
        return round->round;
    }

    uint32_t CurrentId(uint64_t channel, uint64_t interaction) {
        auto* round = Current(channel, interaction);
        return round ? round->round : 0;
    }

    void Enqueue(uint32_t id, bool accepted) {
        if (auto* round = Find(id)) {
            if (accepted) {
                ++round->enqueued;
            } else {
                ++round->queue_rejected;
                Complete(*round);
            }
        }
    }

    void Reset(uint32_t generation) {
        for (auto& round : rounds_) {
            if (round.round && !round.reported) {
                ++round.resets;
                round.generation_last = generation;
            }
        }
    }

    void Clear(uint32_t id, bool pcm) {
        if (auto* round = Find(id)) {
            ++(pcm ? round->cleared_pcm : round->cleared_decode);
            Complete(*round);
        }
    }

    void Decode(uint32_t id, bool success, bool empty, bool committed) {
        if (auto* round = Find(id)) {
            ++(success ? round->decoded : round->decode_failed);
            if (success && empty) {
                ++round->empty_pcm;
            }
            if (committed) {
                ++round->pcm_queued;
            } else {
                if (success) {
                    ++round->decode_discarded;
                }
                Complete(*round);
            }
        }
    }

    void Write(uint32_t id, bool checked, bool success) {
        if (auto* round = Find(id)) {
            if (!checked) {
                ++round->write_unchecked;
            } else {
                ++(success ? round->write_ok : round->write_failed);
            }
            Complete(*round);
        }
    }

    void Close(uint32_t id, const char* reason) {
        if (auto* round = Find(id)) {
            if (!round->closed) {
                round->closed = true;
                round->reason = reason;
            }
            Report(*round);
        }
    }

    void Cancel(const char* reason) {
        for (auto& round : rounds_) {
            if (round.round && !round.reported) {
                Close(round.round, reason);
            }
        }
    }

private:
    Summary rounds_[4]{};
    uint32_t sequence_ = 0;

    Summary* Find(uint32_t id) {
        for (auto& round : rounds_) {
            if (id && round.round == id && !round.reported) {
                return &round;
            }
        }
        return nullptr;
    }

    Summary* Current(uint64_t channel, uint64_t interaction) {
        Summary* result = nullptr;
        for (auto& round : rounds_) {
            if (round.round && !round.closed && !round.reported && round.channel == channel &&
                round.interaction == interaction && (!result || round.round > result->round)) {
                result = &round;
            }
        }
        return result;
    }

    Summary& Allocate(uint64_t channel, uint64_t interaction, uint32_t generation) {
        auto* target = &rounds_[0];
        for (auto& round : rounds_) {
            if (!round.round || round.reported) {
                target = &round;
                break;
            }
            if (round.round < target->round) {
                target = &round;
            }
        }
        if (target->round && !target->reported) {
            // 极端重叠时显式报告未完成数，不能伪装成正常排空。
            target->closed = true;
            target->reason = "capacity";
            target->reported = true;
            if (on_summary) {
                on_summary(*target);
            }
        }
        *target = {};
        if (++sequence_ == 0) {
            ++sequence_;
        }
        target->round = sequence_;
        target->channel = channel;
        target->interaction = interaction;
        target->generation_first = target->generation_last = generation;
        return *target;
    }

    void Complete(Summary& round) {
        if (round.pending) {
            --round.pending;
        }
        Report(round);
    }

    void Report(Summary& round) {
        if (round.closed && !round.pending && !round.reported) {
            round.reported = true;
            if (on_summary) {
                on_summary(round);
            }
        }
    }
};
