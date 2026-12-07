#include "src/core/scheduler.h"

#include <algorithm>

namespace illuminator::core {

Scheduler::Scheduler(size_t max_instances, size_t band_reserve)
    : max_instances_(max_instances == 0
                         ? 1
                         : (max_instances > kMaxInstances ? kMaxInstances
                                                          : max_instances)),
      slots_(new Slot[max_instances_]),
      band_reserve_(std::max(size_t{1}, band_reserve)) {}

Status Scheduler::Register(uint32_t instance_id, Band band, Budget budget,
                           InstanceHandle* out_handle) noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (instance_id == 0 || out_handle == nullptr ||
        static_cast<uint8_t>(band) > 3 || budget.max_step_us == 0 ||
        budget.max_bytes == 0) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid scheduler registration");
    }
    Slot* free_slot = nullptr;
    size_t free_index = 0;
    for (size_t index = 0; index < max_instances_; ++index) {
        Slot& slot = slots_[index];
        if (slot.occupied && slot.instance_id == instance_id) {
            return Status::Error(StatusCode::kState,
                                 "instance is already registered");
        }
        if (!slot.occupied && free_slot == nullptr) {
            free_slot = &slot;
            free_index = index;
        }
    }
    if (free_slot == nullptr) {
        return Status::Error(StatusCode::kQuota,
                             "scheduler instance capacity exceeded");
    }
    ++free_slot->generation;
    if (free_slot->generation == 0)
        ++free_slot->generation;
    free_slot->instance_id = instance_id;
    free_slot->band = band;
    free_slot->budget = budget;
    free_slot->task_head = 0;
    free_slot->task_count = 0;
    free_slot->occupied = true;
    free_slot->queued = false;
    free_slot->in_flight = false;
    free_slot->pending_tick = false;
    free_slot->has_tick = false;
    free_slot->over_budget_steps = 0;
    free_slot->budget_exhausted_steps = 0;
    *out_handle = InstanceHandle{static_cast<uint16_t>(free_index),
                                 free_slot->generation};
    return Status::Ok();
}

Status Scheduler::Unregister(InstanceHandle handle) noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    Slot* slot = nullptr;
    if (!Resolve(handle, &slot)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "stale instance handle");
    }
    if (slot->in_flight || slot->task_count != 0 || slot->queued) {
        return Status::Error(StatusCode::kState,
                             "instance still has scheduled work");
    }
    slot->occupied = false;
    slot->instance_id = 0;
    return Status::Ok();
}

Status Scheduler::Cancel(InstanceHandle handle) noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    Slot* slot = nullptr;
    if (!Resolve(handle, &slot))
        return Status::Error(StatusCode::kInvalidArgument,
                             "stale instance handle");
    dropped_tasks_ += slot->task_count;
    slot->task_count = 0;
    slot->task_head = 0;
    slot->pending_tick = false;
    slot->timer_tasks.fill(false);
    if (slot->queued) {
        auto& queue = bands_[static_cast<uint8_t>(slot->band)];
        size_t kept = 0;
        const size_t count = queue.count;
        for (size_t i = 0; i < count; ++i) {
            const auto index = queue.slots[(queue.head + i) % max_instances_];
            if (index != handle.slot)
                queue.slots[(queue.head + kept++) % max_instances_] = index;
        }
        queue.count = kept;
        slot->queued = false;
    }
    return Status::Ok();
}

Status Scheduler::Enqueue(InstanceHandle handle, ScheduledTask task) noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    return EnqueueLocked(handle, task, false);
}

Status Scheduler::EnqueueLocked(InstanceHandle handle, ScheduledTask task,
                                bool timer) noexcept {
    if (task.callback == nullptr) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task callback is null");
    }
    Slot* slot = nullptr;
    if (!Resolve(handle, &slot)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "stale instance handle");
    }
    if (slot->task_count == kTasksPerInstance) {
        ++dropped_tasks_;
        return Status::Error(StatusCode::kBackpressure,
                             "instance task queue is full");
    }
    const size_t tail =
        (slot->task_head + slot->task_count) % kTasksPerInstance;
    slot->tasks[tail] = task;
    slot->timer_tasks[tail] = timer;
    ++slot->task_count;
    if (!slot->in_flight && !slot->queued)
        QueueSlot(handle.slot, *slot);
    return Status::Ok();
}

Status Scheduler::EnqueueBatch(const ScheduledRequest* requests, size_t count,
                               uint64_t tick) noexcept {
    if (count && !requests)
        return Status::Error(StatusCode::kInvalidArgument,
                             "missing timer requests");
    const std::lock_guard<std::mutex> lock(mutex_);
    std::array<const ScheduledRequest*, kMaxInstances> selected{};
    Status result = Status::Ok();
    for (size_t i = 0; i < count; ++i) {
        Slot* slot = nullptr;
        const auto& request = requests[i];
        if (!Resolve(request.instance, &slot) || !request.task.callback) {
            ++dropped_tasks_;
            result = Status::Error(StatusCode::kInvalidArgument,
                                   "invalid timer request");
            continue;
        }
        auto*& existing = selected[request.instance.slot];
        if (!existing || request.deadline_ns < existing->deadline_ns)
            existing = &request;
    }
    std::array<const ScheduledRequest*, kMaxInstances> ordered{};
    size_t size = 0;
    for (auto* request : selected)
        if (request)
            ordered[size++] = request;
    std::sort(ordered.begin(), ordered.begin() + size,
              [this](auto* a, auto* b) {
                  const auto band_a = slots_[a->instance.slot].band;
                  const auto band_b = slots_[b->instance.slot].band;
                  if (band_a != band_b)
                      return band_a < band_b;
                  if (a->deadline_ns != b->deadline_ns)
                      return a->deadline_ns < b->deadline_ns;
                  return a->instance.slot < b->instance.slot;
              });
    for (size_t i = 0; i < size; ++i) {
        const auto& request = *ordered[i];
        Slot& slot = slots_[request.instance.slot];
        if (slot.has_tick && tick <= slot.last_tick)
            continue;
        if (slot.pending_tick) {
            slot.last_tick = tick;
            continue;
        }
        const auto status = EnqueueLocked(request.instance, request.task, true);
        if (!status.ok()) {
            result = status;
            continue;
        }
        slot.has_tick = true;
        slot.last_tick = tick;
        slot.pending_tick = true;
    }
    return result;
}

uint64_t Scheduler::dropped_tasks() const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    return dropped_tasks_;
}

bool Scheduler::TryTake(ScheduledWork* out_work) noexcept {
    if (out_work == nullptr)
        return false;
    const std::lock_guard<std::mutex> lock(mutex_);
    for (size_t attempt = 0; attempt < bands_.size(); ++attempt) {
        const uint8_t band_index = next_band_;
        uint16_t slot_index = 0;
        while (PopBand(static_cast<Band>(band_index), &slot_index)) {
            Slot& slot = slots_[slot_index];
            if (!slot.occupied || !slot.queued || slot.task_count == 0)
                continue;
            bool idle = false;
            if (!slot.in_flight.compare_exchange_strong(idle, true))
                continue;
            slot.queued = false;
            ScheduledTask task = slot.tasks[slot.task_head];
            if (slot.timer_tasks[slot.task_head])
                slot.pending_tick = false;
            slot.tasks[slot.task_head] = ScheduledTask{};
            slot.task_head = (slot.task_head + 1) % kTasksPerInstance;
            --slot.task_count;
            // Each ready band receives its reserved number of dispatches per
            // round.
            if (++band_used_ == band_reserve_) {
                next_band_ = (next_band_ + 1) % bands_.size();
                band_used_ = 0;
            }
            *out_work =
                ScheduledWork{InstanceHandle{slot_index, slot.generation},
                              slot.instance_id, task, slot.budget};
            return true;
        }
        next_band_ = (next_band_ + 1) % bands_.size();
        band_used_ = 0;
    }
    return false;
}

Status Scheduler::Complete(InstanceHandle handle, uint32_t elapsed_us,
                           uint32_t bytes_written) noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    Slot* slot = nullptr;
    if (!Resolve(handle, &slot)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "stale instance handle");
    }
    if (!slot->in_flight)
        return Status::Error(StatusCode::kState,
                             "instance has no in-flight task");
    if (elapsed_us > slot->budget.max_step_us)
        ++slot->over_budget_steps;
    if (bytes_written >= slot->budget.max_bytes)
        ++slot->budget_exhausted_steps;
    slot->in_flight = false;
    if (slot->task_count != 0 && !slot->queued)
        QueueSlot(handle.slot, *slot);
    return Status::Ok();
}

bool Scheduler::IsInFlight(InstanceHandle handle) const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    const Slot* slot = nullptr;
    return Resolve(handle, &slot) && slot->in_flight;
}

uint64_t Scheduler::over_budget_steps(InstanceHandle handle) const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    const Slot* slot = nullptr;
    return Resolve(handle, &slot) ? slot->over_budget_steps : 0;
}

uint64_t Scheduler::budget_exhausted_steps(
    InstanceHandle handle) const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    const Slot* slot = nullptr;
    return Resolve(handle, &slot) ? slot->budget_exhausted_steps : 0;
}

bool Scheduler::Resolve(InstanceHandle handle, Slot** out_slot) noexcept {
    if (handle.slot >= max_instances_)
        return false;
    Slot& slot = slots_[handle.slot];
    if (!slot.occupied || slot.generation != handle.generation)
        return false;
    *out_slot = &slot;
    return true;
}

bool Scheduler::Resolve(InstanceHandle handle,
                        const Slot** out_slot) const noexcept {
    if (handle.slot >= max_instances_)
        return false;
    const Slot& slot = slots_[handle.slot];
    if (!slot.occupied || slot.generation != handle.generation)
        return false;
    *out_slot = &slot;
    return true;
}

void Scheduler::QueueSlot(size_t slot_index, Slot& slot) noexcept {
    BandQueue& queue = bands_[static_cast<uint8_t>(slot.band)];
    const size_t tail = (queue.head + queue.count) % max_instances_;
    queue.slots[tail] = static_cast<uint16_t>(slot_index);
    ++queue.count;
    slot.queued = true;
}

bool Scheduler::PopBand(Band band, uint16_t* out_slot) noexcept {
    BandQueue& queue = bands_[static_cast<uint8_t>(band)];
    if (queue.count == 0)
        return false;
    *out_slot = queue.slots[queue.head];
    queue.head = (queue.head + 1) % max_instances_;
    --queue.count;
    return true;
}

}  // namespace illuminator::core
