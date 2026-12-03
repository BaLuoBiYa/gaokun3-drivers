// SPDX-License-Identifier: Apache-2.0
// Lightweight net.reactivated.Fprint D-Bus daemon for Huawei MateBook E Go (gaokun3)
// Wraps gaokun3::Transport, gaokun3::Core, and gaokun3-matcher for GNOME / fprintd / PAM.

#include "Core.h"
#include "Transport.h"

#include <systemd/sd-bus.h>

#include <sys/eventfd.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <pwd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr const char* kBusName      = "net.reactivated.Fprint";
constexpr const char* kManagerPath  = "/net/reactivated/Fprint/Manager";
constexpr const char* kManagerIface = "net.reactivated.Fprint.Manager";
constexpr const char* kDevicePath   = "/net/reactivated/Fprint/Device/0";
constexpr const char* kDeviceIface  = "net.reactivated.Fprint.Device";
constexpr const char* kStateDir     = "/var/lib/fprint/gaokun3";

constexpr const char* kErrNoSuchDevice      = "net.reactivated.Fprint.Error.NoSuchDevice";
constexpr const char* kErrClaimDevice       = "net.reactivated.Fprint.Error.ClaimDevice";
constexpr const char* kErrAlreadyInUse      = "net.reactivated.Fprint.Error.AlreadyInUse";
constexpr const char* kErrInternal          = "net.reactivated.Fprint.Error.Internal";
constexpr const char* kErrPermissionDenied  = "net.reactivated.Fprint.Error.PermissionDenied";
constexpr const char* kErrNoEnrolledPrints  = "net.reactivated.Fprint.Error.NoEnrolledPrints";
constexpr const char* kErrNoActionInProg    = "net.reactivated.Fprint.Error.NoActionInProgress";
constexpr const char* kErrInvalidFingername = "net.reactivated.Fprint.Error.InvalidFingername";

const std::vector<std::pair<int32_t, const char*>> kFingerTable = {
    {1,  "left-thumb"},
    {2,  "left-index-finger"},
    {3,  "left-middle-finger"},
    {4,  "left-ring-finger"},
    {5,  "left-little-finger"},
    {6,  "right-thumb"},
    {7,  "right-index-finger"},
    {8,  "right-middle-finger"},
    {9,  "right-ring-finger"},
    {10, "right-little-finger"},
};

int32_t fingerNameToId(const std::string& name) {
    for (const auto& [id, s] : kFingerTable) {
        if (name == s) return id;
    }
    return 0;
}

const char* fingerIdToName(int32_t id) {
    for (const auto& [fid, s] : kFingerTable) {
        if (fid == id) return s;
    }
    return nullptr;
}

std::string sanitizeUser(const std::string& u) {
    std::string out;
    for (char c : u) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        }
    }
    return out;
}

bool resolveUsername(sd_bus* bus, sd_bus_message* m, const char* req_user,
                     std::string& out_user, sd_bus_error* ret_error) {
    sd_bus_creds* creds = nullptr;
    int r = sd_bus_query_sender_creds(m, SD_BUS_CREDS_EUID | SD_BUS_CREDS_AUGMENT, &creds);
    if (r < 0) {
        sd_bus_error_set_const(ret_error, kErrPermissionDenied, "Failed to query caller credentials");
        return false;
    }
    uid_t euid = 0;
    r = sd_bus_creds_get_euid(creds, &euid);
    sd_bus_creds_unref(creds);
    if (r < 0) {
        sd_bus_error_set_const(ret_error, kErrPermissionDenied, "Failed to get caller UID");
        return false;
    }

    struct passwd* pw = getpwuid(euid);
    std::string caller_name = (pw && pw->pw_name) ? pw->pw_name : "";

    std::string target = (req_user && req_user[0] != '\0') ? req_user : caller_name;
    if (target.empty()) {
        sd_bus_error_set_const(ret_error, kErrPermissionDenied, "Unknown user");
        return false;
    }
    if (euid != 0 && target != caller_name) {
        sd_bus_error_set_const(ret_error, kErrPermissionDenied, "Not allowed to access another user's prints");
        return false;
    }
    out_user = sanitizeUser(target);
    if (out_user.empty()) {
        sd_bus_error_set_const(ret_error, kErrInternal, "Invalid username");
        return false;
    }
    (void)bus;
    return true;
}

std::string userStorePath(const std::string& user) {
    std::string dir = std::string(kStateDir) + "/" + user;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    chmod(kStateDir, 0700);
    chmod(dir.c_str(), 0700);
    return dir + "/templates.db";
}

struct BusEvent {
    enum Type { kEnrollStatus, kVerifyStatus, kPropChanged } type;
    std::string status;
    bool done = false;
    std::string prop_name;
};

struct Daemon {
    sd_bus* bus = nullptr;
    int evfd = -1;
    const gaokun3::SensorProfile* profile = nullptr;
    std::unique_ptr<gaokun3::Transport> transport;
    bool transport_started = false;

    std::string claimed_by;
    std::string claimed_user;

    enum class Action { kNone, kEnroll, kVerify };
    Action action = Action::kNone;
    std::atomic<bool> cancel_flag{false};
    std::thread worker;

    std::atomic<bool> finger_present{false};
    std::atomic<bool> finger_needed{false};

    std::mutex q_mtx;
    std::deque<BusEvent> queue;

    void pushEvent(BusEvent ev) {
        {
            std::lock_guard<std::mutex> lk(q_mtx);
            queue.push_back(std::move(ev));
        }
        uint64_t one = 1;
        ssize_t n = write(evfd, &one, sizeof(one));
        (void)n;
    }

    void setFingerPresent(bool v) {
        if (finger_present.exchange(v) != v) {
            pushEvent({BusEvent::kPropChanged, "", false, "finger-present"});
        }
    }

    void setFingerNeeded(bool v) {
        if (finger_needed.exchange(v) != v) {
            pushEvent({BusEvent::kPropChanged, "", false, "finger-needed"});
        }
    }

    void emitPropChanged(const std::string& prop) {
        sd_bus_message* sig = nullptr;
        if (sd_bus_message_new_signal(bus, &sig, kDevicePath,
                                      "org.freedesktop.DBus.Properties",
                                      "PropertiesChanged") < 0)
            return;
        sd_bus_message_append(sig, "s", kDeviceIface);
        sd_bus_message_open_container(sig, 'a', "{sv}");
        if (prop == "num-enroll-stages") {
            int32_t stages = claimed_by.empty() ? -1 : static_cast<int32_t>(gaokun3::kStages);
            sd_bus_message_open_container(sig, 'e', "sv");
            sd_bus_message_append(sig, "s", "num-enroll-stages");
            sd_bus_message_open_container(sig, 'v', "i");
            sd_bus_message_append(sig, "i", stages);
            sd_bus_message_close_container(sig);
            sd_bus_message_close_container(sig);
        } else if (prop == "finger-present") {
            int v = finger_present.load() ? 1 : 0;
            sd_bus_message_open_container(sig, 'e', "sv");
            sd_bus_message_append(sig, "s", "finger-present");
            sd_bus_message_open_container(sig, 'v', "b");
            sd_bus_message_append(sig, "b", v);
            sd_bus_message_close_container(sig);
            sd_bus_message_close_container(sig);
        } else if (prop == "finger-needed") {
            int v = finger_needed.load() ? 1 : 0;
            sd_bus_message_open_container(sig, 'e', "sv");
            sd_bus_message_append(sig, "s", "finger-needed");
            sd_bus_message_open_container(sig, 'v', "b");
            sd_bus_message_append(sig, "b", v);
            sd_bus_message_close_container(sig);
            sd_bus_message_close_container(sig);
        }
        sd_bus_message_close_container(sig);
        sd_bus_message_open_container(sig, 'a', "s");
        sd_bus_message_close_container(sig);
        sd_bus_send(bus, sig, nullptr);
        sd_bus_message_unref(sig);
    }

    void drainEvents() {
        uint64_t cnt = 0;
        while (read(evfd, &cnt, sizeof(cnt)) > 0) {}

        std::deque<BusEvent> local;
        {
            std::lock_guard<std::mutex> lk(q_mtx);
            local.swap(queue);
        }
        for (const auto& ev : local) {
            if (ev.type == BusEvent::kEnrollStatus) {
                sd_bus_emit_signal(bus, kDevicePath, kDeviceIface, "EnrollStatus",
                                   "sb", ev.status.c_str(), ev.done ? 1 : 0);
            } else if (ev.type == BusEvent::kVerifyStatus) {
                sd_bus_emit_signal(bus, kDevicePath, kDeviceIface, "VerifyStatus",
                                   "sb", ev.status.c_str(), ev.done ? 1 : 0);
            } else if (ev.type == BusEvent::kPropChanged) {
                emitPropChanged(ev.prop_name);
            }
        }
    }

    bool ensureTransportStarted() {
        if (transport_started) return true;
        if (!transport) transport = std::make_unique<gaokun3::Transport>(*profile);
        if (!transport->start()) {
            std::cerr << "gk3-fprintd: transport.start() failed\n";
            return false;
        }
        transport_started = true;
        return true;
    }

    void stopWorker() {
        cancel_flag.store(true);
        if (worker.joinable()) worker.join();
        cancel_flag.store(false);
        action = Action::kNone;
        setFingerNeeded(false);
        setFingerPresent(false);
    }

    void releaseDevice() {
        stopWorker();
        if (transport_started && transport) {
            transport->stop();
            transport_started = false;
        }
        claimed_by.clear();
        claimed_user.clear();
        emitPropChanged("num-enroll-stages");
    }

    void runEnroll(std::string user, int32_t finger_id) {
        gaokun3::Store store(userStorePath(user), *profile);
        store.load();

        gaokun3::Frames taken;
        bool wait_up = false;

        // If finger is already down at start, wait for lift first.
        uint8_t st = 0;
        if (transport->status(&st) && st != 0) {
            wait_up = true;
            setFingerPresent(true);
        }
        setFingerNeeded(true);

        while (!cancel_flag.load()) {
            if (!transport->status(&st)) {
                pushEvent({BusEvent::kEnrollStatus, "enroll-unknown-error", true, ""});
                break;
            }
            setFingerPresent(st != 0);

            if (wait_up) {
                if (st == 0) {
                    wait_up = false;
                } else {
                    transport->discardPending();
                    std::this_thread::sleep_for(std::chrono::milliseconds(40));
                }
                continue;
            }

            if (st == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                continue;
            }

            Gaokun3Frame frame{};
            bool usable = false;
            if (!transport->capture(&frame, &usable)) {
                pushEvent({BusEvent::kEnrollStatus, "enroll-unknown-error", true, ""});
                break;
            }
            wait_up = true;

            if (cancel_flag.load()) break;

            if (!usable) {
                pushEvent({BusEvent::kEnrollStatus, "enroll-retry-scan", false, ""});
                continue;
            }

            auto verdict = gaokun3::checkEnrollFrame(frame, taken);
            if (verdict == gaokun3::EnrollFrame::kPartial) {
                pushEvent({BusEvent::kEnrollStatus, "enroll-finger-not-centered", false, ""});
                continue;
            }
            if (verdict == gaokun3::EnrollFrame::kRepeat) {
                pushEvent({BusEvent::kEnrollStatus, "enroll-remove-and-retry", false, ""});
                continue;
            }

            taken.push_back(frame);
            if (taken.size() < gaokun3::kStages) {
                pushEvent({BusEvent::kEnrollStatus, "enroll-stage-passed", false, ""});
            } else {
                // Save enrollment (replace if same finger_id existed)
                auto it = std::find_if(store.enrollments.begin(), store.enrollments.end(),
                                       [finger_id](const gaokun3::Enrollment& e) { return e.id == finger_id; });
                if (it != store.enrollments.end()) {
                    it->frames = std::move(taken);
                    it->features.reset();
                } else {
                    gaokun3::Enrollment e{};
                    e.id = finger_id;
                    e.frames = std::move(taken);
                    store.enrollments.push_back(std::move(e));
                }
                if (store.authenticatorId == 0) store.authenticatorId = gaokun3::randomId();
                if (!store.save()) {
                    pushEvent({BusEvent::kEnrollStatus, "enroll-failed", true, ""});
                } else {
                    pushEvent({BusEvent::kEnrollStatus, "enroll-completed", true, ""});
                }
                break;
            }
        }
        setFingerNeeded(false);
    }

    void runVerify(std::string user, int32_t target_id) {
        gaokun3::Store store(userStorePath(user), *profile);
        if (!store.load() || store.enrollments.empty()) {
            pushEvent({BusEvent::kVerifyStatus, "verify-unknown-error", true, ""});
            return;
        }

        std::vector<size_t> indices;
        for (size_t i = 0; i < store.enrollments.size(); ++i) {
            if (target_id == 0 || store.enrollments[i].id == target_id) {
                indices.push_back(i);
            }
        }
        if (indices.empty()) {
            pushEvent({BusEvent::kVerifyStatus, "verify-unknown-error", true, ""});
            return;
        }

        // Prebuild feature caches for fast matching.
        gaokun3::prepare(store.enrollments);

        bool wait_up = false;
        setFingerNeeded(true);

        while (!cancel_flag.load()) {
            uint8_t st = 0;
            if (!transport->status(&st)) {
                pushEvent({BusEvent::kVerifyStatus, "verify-unknown-error", true, ""});
                break;
            }
            setFingerPresent(st != 0);

            if (wait_up) {
                if (st == 0) {
                    wait_up = false;
                } else {
                    transport->discardPending();
                    std::this_thread::sleep_for(std::chrono::milliseconds(40));
                }
                continue;
            }

            if (st == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                continue;
            }

            Gaokun3Frame frame{};
            bool usable = false;
            if (!transport->capture(&frame, &usable)) {
                pushEvent({BusEvent::kVerifyStatus, "verify-unknown-error", true, ""});
                break;
            }
            wait_up = true;

            if (cancel_flag.load()) break;

            if (!usable) {
                pushEvent({BusEvent::kVerifyStatus, "verify-retry-scan", false, ""});
                continue;
            }

            gaokun3::FrameFeatures probe(frame);
            float best_score = 0.0f;
            float best_frame_score = 0.0f;
            size_t best_idx = 0;
            bool matched = false;

            for (size_t idx : indices) {
                float bf = 0.0f;
                float sc = gaokun3::score(probe, store.enrollments[idx], &bf, 2);
                if (sc > best_score) {
                    best_score = sc;
                    best_frame_score = bf;
                    best_idx = idx;
                }
            }

            if (best_score >= gaokun3::kMatchThreshold) {
                matched = true;
                auto& e = store.enrollments[best_idx];
                if (gaokun3::shouldLearn(probe, e, best_score, best_frame_score, 2)) {
                    gaokun3::learn(e, frame);
                    store.save();
                }
            }

            std::cerr << "gk3-fprintd: verify score=" << best_score
                      << " (best_frame=" << best_frame_score << ") -> "
                      << (matched ? "MATCH" : "NO_MATCH") << "\n";

            pushEvent({BusEvent::kVerifyStatus, matched ? "verify-match" : "verify-no-match", true, ""});
            break;
        }
        setFingerNeeded(false);
    }
};

static volatile sig_atomic_t g_quit = 0;
static void onSignal(int) { g_quit = 1; }

// ---- Manager methods ----
int methodGetDevices(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* d = static_cast<Daemon*>(userdata);
    sd_bus_message* reply = nullptr;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "o");
    if (r < 0) { sd_bus_message_unref(reply); return r; }
    if (d->profile) {
        r = sd_bus_message_append(reply, "o", kDevicePath);
        if (r < 0) { sd_bus_message_unref(reply); return r; }
    }
    sd_bus_message_close_container(reply);
    r = sd_bus_send(sd_bus_message_get_bus(m), reply, nullptr);
    sd_bus_message_unref(reply);
    return r;
}

int methodGetDefaultDevice(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    if (!d->profile) {
        return sd_bus_error_set_const(err, kErrNoSuchDevice, "No fingerprint device found");
    }
    return sd_bus_reply_method_return(m, "o", kDevicePath);
}

// ---- Device Properties (custom handler because fprintd uses hyphenated property names) ----
void appendDeviceProp(sd_bus_message* reply, const Daemon* d, const char* prop) {
    if (std::strcmp(prop, "name") == 0) {
        sd_bus_message_open_container(reply, 'v', "s");
        sd_bus_message_append(reply, "s", d->profile ? d->profile->name : "Unknown");
        sd_bus_message_close_container(reply);
    } else if (std::strcmp(prop, "num-enroll-stages") == 0) {
        int32_t stages = d->claimed_by.empty() ? -1 : static_cast<int32_t>(gaokun3::kStages);
        sd_bus_message_open_container(reply, 'v', "i");
        sd_bus_message_append(reply, "i", stages);
        sd_bus_message_close_container(reply);
    } else if (std::strcmp(prop, "scan-type") == 0) {
        sd_bus_message_open_container(reply, 'v', "s");
        sd_bus_message_append(reply, "s", "press");
        sd_bus_message_close_container(reply);
    } else if (std::strcmp(prop, "finger-present") == 0) {
        sd_bus_message_open_container(reply, 'v', "b");
        sd_bus_message_append(reply, "b", d->finger_present.load() ? 1 : 0);
        sd_bus_message_close_container(reply);
    } else if (std::strcmp(prop, "finger-needed") == 0) {
        sd_bus_message_open_container(reply, 'v', "b");
        sd_bus_message_append(reply, "b", d->finger_needed.load() ? 1 : 0);
        sd_bus_message_close_container(reply);
    }
}

int handleDeviceProperties(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    if (!sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get") &&
        !sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "GetAll")) {
        return 0; // let vtable handle everything else
    }
    auto* d = static_cast<Daemon*>(userdata);
    const char* iface = nullptr;
    if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get")) {
        const char* prop = nullptr;
        int r = sd_bus_message_read(m, "ss", &iface, &prop);
        if (r < 0) return r;
        if (!iface || (iface[0] != '\0' && std::strcmp(iface, kDeviceIface) != 0)) {
            return sd_bus_error_set_const(err, SD_BUS_ERROR_UNKNOWN_INTERFACE, "Unknown interface");
        }
        if (!prop || (std::strcmp(prop, "name") != 0 &&
                      std::strcmp(prop, "num-enroll-stages") != 0 &&
                      std::strcmp(prop, "scan-type") != 0 &&
                      std::strcmp(prop, "finger-present") != 0 &&
                      std::strcmp(prop, "finger-needed") != 0)) {
            return sd_bus_error_set_const(err, SD_BUS_ERROR_UNKNOWN_PROPERTY, "Unknown property");
        }
        sd_bus_message* reply = nullptr;
        r = sd_bus_message_new_method_return(m, &reply);
        if (r < 0) return r;
        appendDeviceProp(reply, d, prop);
        r = sd_bus_send(d->bus, reply, nullptr);
        sd_bus_message_unref(reply);
        return r < 0 ? r : 1;
    } else {
        int r = sd_bus_message_read(m, "s", &iface);
        if (r < 0) return r;
        if (!iface || (iface[0] != '\0' && std::strcmp(iface, kDeviceIface) != 0)) {
            return sd_bus_error_set_const(err, SD_BUS_ERROR_UNKNOWN_INTERFACE, "Unknown interface");
        }
        sd_bus_message* reply = nullptr;
        r = sd_bus_message_new_method_return(m, &reply);
        if (r < 0) return r;
        sd_bus_message_open_container(reply, 'a', "{sv}");
        const char* props[] = {"name", "num-enroll-stages", "scan-type", "finger-present", "finger-needed"};
        for (const char* p : props) {
            sd_bus_message_open_container(reply, 'e', "sv");
            sd_bus_message_append(reply, "s", p);
            appendDeviceProp(reply, d, p);
            sd_bus_message_close_container(reply);
        }
        sd_bus_message_close_container(reply);
        r = sd_bus_send(d->bus, reply, nullptr);
        sd_bus_message_unref(reply);
        return r < 0 ? r : 1;
    }
}

// ---- Device methods ----
int methodListEnrolledFingers(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* req_user = nullptr;
    int r = sd_bus_message_read(m, "s", &req_user);
    if (r < 0) return r;

    std::string user;
    if (!resolveUsername(d->bus, m, req_user, user, err)) return -EACCES;

    gaokun3::Store store(userStorePath(user), *d->profile);
    store.load();
    if (store.enrollments.empty()) {
        return sd_bus_error_set_const(err, kErrNoEnrolledPrints, "User doesn't have any fingerprints enrolled");
    }

    sd_bus_message* reply = nullptr;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    sd_bus_message_open_container(reply, 'a', "s");
    for (const auto& e : store.enrollments) {
        if (const char* name = fingerIdToName(e.id)) {
            sd_bus_message_append(reply, "s", name);
        }
    }
    sd_bus_message_close_container(reply);
    r = sd_bus_send(d->bus, reply, nullptr);
    sd_bus_message_unref(reply);
    return r;
}

int methodDeleteEnrolledFingers(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* req_user = nullptr;
    int r = sd_bus_message_read(m, "s", &req_user);
    if (r < 0) return r;

    std::string user;
    if (!resolveUsername(d->bus, m, req_user, user, err)) return -EACCES;

    gaokun3::Store store(userStorePath(user), *d->profile);
    store.load();
    store.enrollments.clear();
    store.authenticatorId = 0;
    store.save();
    return sd_bus_reply_method_return(m, "");
}

int methodDeleteEnrolledFingers2(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (d->claimed_by.empty() || d->claimed_by != sender) {
        return sd_bus_error_set_const(err, kErrClaimDevice, "Device was not claimed");
    }
    gaokun3::Store store(userStorePath(d->claimed_user), *d->profile);
    store.load();
    store.enrollments.clear();
    store.authenticatorId = 0;
    store.save();
    return sd_bus_reply_method_return(m, "");
}

int methodDeleteEnrolledFinger(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (d->claimed_by.empty() || d->claimed_by != sender) {
        return sd_bus_error_set_const(err, kErrClaimDevice, "Device was not claimed");
    }
    const char* finger = nullptr;
    int r = sd_bus_message_read(m, "s", &finger);
    if (r < 0) return r;

    int32_t fid = fingerNameToId(finger ? finger : "");
    if (fid == 0) {
        return sd_bus_error_set_const(err, kErrInvalidFingername, "Invalid finger name");
    }

    gaokun3::Store store(userStorePath(d->claimed_user), *d->profile);
    store.load();
    auto it = std::remove_if(store.enrollments.begin(), store.enrollments.end(),
                             [fid](const gaokun3::Enrollment& e) { return e.id == fid; });
    if (it == store.enrollments.end()) {
        return sd_bus_error_set_const(err, kErrNoEnrolledPrints, "Finger not enrolled");
    }
    store.enrollments.erase(it, store.enrollments.end());
    if (store.enrollments.empty()) store.authenticatorId = 0;
    store.save();
    return sd_bus_reply_method_return(m, "");
}

int methodClaim(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* req_user = nullptr;
    int r = sd_bus_message_read(m, "s", &req_user);
    if (r < 0) return r;

    const char* sender = sd_bus_message_get_sender(m);
    if (!d->claimed_by.empty()) {
        return sd_bus_error_set_const(err, kErrAlreadyInUse, "Device is already claimed");
    }

    std::string user;
    if (!resolveUsername(d->bus, m, req_user, user, err)) return -EACCES;

    d->claimed_by = sender ? sender : "";
    d->claimed_user = user;
    d->emitPropChanged("num-enroll-stages");
    return sd_bus_reply_method_return(m, "");
}

int methodRelease(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (d->claimed_by.empty() || d->claimed_by != sender) {
        return sd_bus_error_set_const(err, kErrClaimDevice, "Device was not claimed");
    }
    d->releaseDevice();
    return sd_bus_reply_method_return(m, "");
}

int methodEnrollStart(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (d->claimed_by.empty() || d->claimed_by != sender) {
        return sd_bus_error_set_const(err, kErrClaimDevice, "Device was not claimed");
    }
    if (d->action != Daemon::Action::kNone) {
        return sd_bus_error_set_const(err, kErrAlreadyInUse, "An action is already in progress");
    }
    const char* finger = nullptr;
    int r = sd_bus_message_read(m, "s", &finger);
    if (r < 0) return r;

    int32_t fid = fingerNameToId(finger ? finger : "");
    if (fid == 0) {
        return sd_bus_error_set_const(err, kErrInvalidFingername, "Invalid finger name");
    }

    gaokun3::Store store(userStorePath(d->claimed_user), *d->profile);
    store.load();
    bool exists = std::any_of(store.enrollments.begin(), store.enrollments.end(),
                              [fid](const gaokun3::Enrollment& e) { return e.id == fid; });
    if (!exists && store.enrollments.size() >= gaokun3::kMaxFingers) {
        return sd_bus_error_set_const(err, kErrInternal, "Maximum number of enrolled fingers reached");
    }

    if (!d->ensureTransportStarted()) {
        return sd_bus_error_set_const(err, kErrInternal, "Failed to initialize fingerprint sensor");
    }

    d->action = Daemon::Action::kEnroll;
    d->cancel_flag.store(false);
    std::string user = d->claimed_user;
    d->worker = std::thread([d, user, fid]() { d->runEnroll(user, fid); });
    return sd_bus_reply_method_return(m, "");
}

int methodEnrollStop(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (d->claimed_by.empty() || d->claimed_by != sender) {
        return sd_bus_error_set_const(err, kErrClaimDevice, "Device was not claimed");
    }
    if (d->action != Daemon::Action::kEnroll) {
        return sd_bus_error_set_const(err, kErrNoActionInProg, "No enrollment in progress");
    }
    d->stopWorker();
    return sd_bus_reply_method_return(m, "");
}

int methodVerifyStart(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (d->claimed_by.empty() || d->claimed_by != sender) {
        return sd_bus_error_set_const(err, kErrClaimDevice, "Device was not claimed");
    }
    if (d->action != Daemon::Action::kNone) {
        return sd_bus_error_set_const(err, kErrAlreadyInUse, "An action is already in progress");
    }
    const char* finger = nullptr;
    int r = sd_bus_message_read(m, "s", &finger);
    if (r < 0) return r;

    std::string fstr = finger ? finger : "any";
    int32_t target_id = 0;
    if (fstr != "any") {
        target_id = fingerNameToId(fstr);
        if (target_id == 0) {
            return sd_bus_error_set_const(err, kErrInvalidFingername, "Invalid finger name");
        }
    }

    gaokun3::Store store(userStorePath(d->claimed_user), *d->profile);
    store.load();
    if (store.enrollments.empty()) {
        return sd_bus_error_set_const(err, kErrNoEnrolledPrints, "No enrolled prints for user");
    }
    if (target_id != 0) {
        bool found = std::any_of(store.enrollments.begin(), store.enrollments.end(),
                                 [target_id](const gaokun3::Enrollment& e) { return e.id == target_id; });
        if (!found) {
            return sd_bus_error_set_const(err, kErrNoEnrolledPrints, "Requested finger is not enrolled");
        }
    }

    if (!d->ensureTransportStarted()) {
        return sd_bus_error_set_const(err, kErrInternal, "Failed to initialize fingerprint sensor");
    }

    d->action = Daemon::Action::kVerify;
    d->cancel_flag.store(false);
    sd_bus_emit_signal(d->bus, kDevicePath, kDeviceIface, "VerifyFingerSelected", "s", fstr.c_str());

    std::string user = d->claimed_user;
    d->worker = std::thread([d, user, target_id]() { d->runVerify(user, target_id); });
    return sd_bus_reply_method_return(m, "");
}

int methodVerifyStop(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (d->claimed_by.empty() || d->claimed_by != sender) {
        return sd_bus_error_set_const(err, kErrClaimDevice, "Device was not claimed");
    }
    if (d->action != Daemon::Action::kVerify) {
        return sd_bus_error_set_const(err, kErrNoActionInProg, "No verification in progress");
    }
    d->stopWorker();
    return sd_bus_reply_method_return(m, "");
}

int onNameOwnerChanged(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* d = static_cast<Daemon*>(userdata);
    const char* name = nullptr;
    const char* old_owner = nullptr;
    const char* new_owner = nullptr;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) >= 0) {
        if (!d->claimed_by.empty() && name && d->claimed_by == name && (!new_owner || new_owner[0] == '\0')) {
            std::cerr << "gk3-fprintd: client " << name << " disconnected, releasing device\n";
            d->releaseDevice();
        }
    }
    return 0;
}

const sd_bus_vtable kManagerVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("GetDevices", "", "ao", methodGetDevices, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetDefaultDevice", "", "o", methodGetDefaultDevice, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

const sd_bus_vtable kDeviceVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("ListEnrolledFingers", "s", "as", methodListEnrolledFingers, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DeleteEnrolledFingers", "s", "", methodDeleteEnrolledFingers, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DeleteEnrolledFingers2", "", "", methodDeleteEnrolledFingers2, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DeleteEnrolledFinger", "s", "", methodDeleteEnrolledFinger, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Claim", "s", "", methodClaim, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Release", "", "", methodRelease, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("VerifyStart", "s", "", methodVerifyStart, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("VerifyStop", "", "", methodVerifyStop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("EnrollStart", "s", "", methodEnrollStart, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("EnrollStop", "", "", methodEnrollStop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("VerifyFingerSelected", "s", 0),
    SD_BUS_SIGNAL("VerifyStatus", "sb", 0),
    SD_BUS_SIGNAL("EnrollStatus", "sb", 0),
    SD_BUS_VTABLE_END
};

} // namespace

int main() {
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    Daemon d;
    d.profile = gaokun3::Transport::detect();
    if (d.profile) {
        std::cerr << "gk3-fprintd: detected " << d.profile->name
                  << " (" << d.profile->width << "x" << d.profile->height << ")\n";
    } else {
        std::cerr << "gk3-fprintd: warning: no fingerprint sensor detected on GPIO61/62\n";
    }

    d.evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (d.evfd < 0) {
        std::perror("eventfd");
        return 1;
    }

    int r = sd_bus_open_system(&d.bus);
    if (r < 0) {
        std::cerr << "gk3-fprintd: sd_bus_open_system failed: " << std::strerror(-r) << "\n";
        return 1;
    }

    r = sd_bus_add_object_vtable(d.bus, nullptr, kManagerPath, kManagerIface, kManagerVtable, &d);
    if (r < 0) {
        std::cerr << "gk3-fprintd: add Manager vtable failed: " << std::strerror(-r) << "\n";
        return 1;
    }
    if (d.profile) {
        r = sd_bus_add_object(d.bus, nullptr, kDevicePath, handleDeviceProperties, &d);
        if (r < 0) {
            std::cerr << "gk3-fprintd: add Device properties handler failed: " << std::strerror(-r) << "\n";
            return 1;
        }
        r = sd_bus_add_object_vtable(d.bus, nullptr, kDevicePath, kDeviceIface, kDeviceVtable, &d);
        if (r < 0) {
            std::cerr << "gk3-fprintd: add Device vtable failed: " << std::strerror(-r) << "\n";
            return 1;
        }
    }

    sd_bus_match_signal(d.bus, nullptr, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                        "org.freedesktop.DBus", "NameOwnerChanged", onNameOwnerChanged, &d);

    r = sd_bus_request_name(d.bus, kBusName, 0);
    if (r < 0) {
        std::cerr << "gk3-fprintd: sd_bus_request_name(" << kBusName << ") failed: " << std::strerror(-r) << "\n";
        return 1;
    }

    std::cerr << "gk3-fprintd: listening on " << kBusName << "\n";

    while (!g_quit) {
        do {
            r = sd_bus_process(d.bus, nullptr);
        } while (r > 0);
        if (r < 0) break;

        d.drainEvents();

        struct pollfd fds[2];
        fds[0].fd = sd_bus_get_fd(d.bus);
        fds[0].events = static_cast<short>(sd_bus_get_events(d.bus));
        fds[0].revents = 0;
        fds[1].fd = d.evfd;
        fds[1].events = POLLIN;
        fds[1].revents = 0;

        uint64_t usec = 0;
        int timeout_ms = 500;
        if (sd_bus_get_timeout(d.bus, &usec) >= 0 && usec != UINT64_MAX) {
            uint64_t ms = usec / 1000;
            if (ms < static_cast<uint64_t>(timeout_ms)) timeout_ms = static_cast<int>(ms);
        }

        int pr = poll(fds, 2, timeout_ms);
        if (pr < 0 && errno != EINTR) break;
        if (fds[1].revents & POLLIN) {
            d.drainEvents();
        }
    }

    d.releaseDevice();
    sd_bus_unref(d.bus);
    close(d.evfd);
    return 0;
}
