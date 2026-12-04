/*
 * gk3-sensor-proxy - Lightweight net.hadess.SensorProxy D-Bus daemon for
 * HUAWEI MateBook E Go (SC8280XP / gaokun3) SLPI SSC sensors.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Uses a single persistent SscClient session over QRTR/QMI/Protobuf:
 *   - SH3001 accelerometer (accel) -> AccelerometerOrientation
 *   - TCS3701 ambient light (ambient_light, stream_type 0 only) -> LightLevel
 *
 * Enables/disables sensor streams on demand as D-Bus clients Claim/Release,
 * and cleans up automatically on client disconnect (NameOwnerChanged).
 */
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <systemd/sd-bus.h>

#include <set>
#include <string>
#include <vector>

#include "ssc_client.h"
#include "ssc-sensor-accelerometer.pb.h"

using gaokun3::SscClient;
using gaokun3::SscReport;

namespace {

constexpr const char* kBusName = "net.hadess.SensorProxy";
constexpr const char* kObjPath = "/net/hadess/SensorProxy";
constexpr const char* kIface = "net.hadess.SensorProxy";
constexpr const char* kCompassObjPath = "/net/hadess/SensorProxy/Compass";
constexpr const char* kCompassIface = "net.hadess.SensorProxy.Compass";

volatile sig_atomic_t g_stop = 0;

void OnSignal(int) {
    g_stop = 1;
}

const char* kOrientNames[4] = {
    "normal",
    "right-up",
    "bottom-up",
    "left-up",
};

// Corresponding gk3pend -rot angle for each kOrientNames entry:
//   normal (0)    -> 0   (native portrait 1600x2560)
//   right-up (1)  -> 270 (normal landscape 2560x1600)
//   bottom-up (2) -> 180 (inverted portrait)
//   left-up (3)   -> 90  (inverted landscape)
const int kOrientPenRot[4] = { 0, 270, 180, 90 };

constexpr const char* kPenRotFile = "/run/gk3_pen_rot";

void WritePenRotFile(int deg) {
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", kPenRotFile);
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%d\n", deg);
    fclose(f);
    rename(tmp, kPenRotFile);
}

struct ProxyState {
    SscClient client;
    sd_bus* bus = nullptr;

    bool has_accel = false;
    SscUid accel_uid;
    bool accel_streaming = false;
    std::set<std::string> accel_claimers;
    std::string orientation = "undefined";

    bool has_light = false;
    SscUid light_uid;
    bool light_streaming = false;
    std::set<std::string> light_claimers;
    double light_level = 0.0;
    bool light_valid = false;

    int rot_steps = 0;  // 0, 1 (90), 2 (180), 3 (270)
    bool verbose = false;
    float accel_rate = 5.0f;
    float light_rate = 2.0f;
};

void UpdateAccelStream(ProxyState* st) {
    if (!st->has_accel) return;
    bool want = !st->accel_claimers.empty();
    if (want == st->accel_streaming) return;
    std::string err;
    if (want) {
        if (st->client.EnableContinuous(st->accel_uid, st->accel_rate, &err)) {
            st->accel_streaming = true;
            if (st->verbose)
                printf("accel: enabled (%.1f Hz, claimers=%zu)\n",
                       st->accel_rate, st->accel_claimers.size());
        } else {
            fprintf(stderr, "accel: enable failed: %s\n", err.c_str());
        }
    } else {
        if (!st->client.Disable(st->accel_uid, &err)) {
            fprintf(stderr, "accel: disable failed: %s\n", err.c_str());
        }
        st->accel_streaming = false;
        if (st->verbose) printf("accel: disabled\n");
    }
}

void UpdateLightStream(ProxyState* st) {
    if (!st->has_light) return;
    bool want = !st->light_claimers.empty();
    if (want == st->light_streaming) return;
    std::string err;
    if (want) {
        if (st->client.EnableContinuous(st->light_uid, st->light_rate, &err)) {
            st->light_streaming = true;
            if (st->verbose)
                printf("light: enabled (%.1f Hz, claimers=%zu)\n",
                       st->light_rate, st->light_claimers.size());
        } else {
            fprintf(stderr, "light: enable failed: %s\n", err.c_str());
        }
    } else {
        if (!st->client.Disable(st->light_uid, &err)) {
            fprintf(stderr, "light: disable failed: %s\n", err.c_str());
        }
        st->light_streaming = false;
        if (st->verbose) printf("light: disabled\n");
    }
}

void HandleAccelSample(ProxyState* st, float ax, float ay, float az) {
    // Ignore nearly flat posture to avoid spurious rotations on a table.
    const float xy = hypotf(ax, ay);
    if (xy < 3.5f || fabsf(az) > 8.5f) return;

    const float abs_x = fabsf(ax);
    const float abs_y = fabsf(ay);
    const float kPrimaryMin = 5.5f;
    const float kHystMargin = 1.5f;

    int idx = -1;
    // Measured on MateBook E Go (native portrait 1600x2560 DSI-1):
    //   normal landscape upright -> ax ~= +8.3, ay ~= 0 -> right-up (1)
    //   inverted landscape       -> ax ~= -8.3, ay ~= 0 -> left-up (3)
    //   native portrait upright  -> ay ~= +8.3, ax ~= 0 -> normal (0)
    //   native portrait inverted -> ay ~= -8.3, ax ~= 0 -> bottom-up (2)
    if (abs_x >= kPrimaryMin && abs_x > abs_y + kHystMargin) {
        idx = (ax > 0.0f) ? 1 : 3;
    } else if (abs_y >= kPrimaryMin && abs_y > abs_x + kHystMargin) {
        idx = (ay > 0.0f) ? 0 : 2;
    } else {
        return;
    }

    idx = (idx + st->rot_steps) & 3;
    const char* next = kOrientNames[idx];
    if (st->orientation != next) {
        st->orientation = next;
        WritePenRotFile(kOrientPenRot[idx]);
        if (st->verbose) {
            printf("accel: orientation -> %s (pen_rot=%d, ax=%.2f ay=%.2f az=%.2f)\n",
                   next, kOrientPenRot[idx], ax, ay, az);
        }
        if (st->bus) {
            sd_bus_emit_properties_changed(st->bus, kObjPath, kIface,
                                           "AccelerometerOrientation", nullptr);
        }
    }
}

void HandleLightSample(ProxyState* st, double lux) {
    if (lux < 0.0) lux = 0.0;
    const double diff = fabs(lux - st->light_level);
    const double thresh = fmax(1.0, st->light_level * 0.05);
    if (!st->light_valid || diff >= thresh) {
        st->light_level = lux;
        st->light_valid = true;
        if (st->verbose) printf("light: %.1f lux\n", lux);
        if (st->bus) {
            sd_bus_emit_properties_changed(st->bus, kObjPath, kIface,
                                           "LightLevel", nullptr);
        }
    }
}

// ---- D-Bus method handlers ----

int MethodClaimAccelerometer(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (sender && *sender) {
        if (st->verbose) printf("dbus: ClaimAccelerometer from %s\n", sender);
        st->accel_claimers.insert(sender);
        UpdateAccelStream(st);
    }
    return sd_bus_reply_method_return(m, "");
}

int MethodReleaseAccelerometer(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (sender && *sender) {
        if (st->verbose) printf("dbus: ReleaseAccelerometer from %s\n", sender);
        st->accel_claimers.erase(sender);
        UpdateAccelStream(st);
    }
    return sd_bus_reply_method_return(m, "");
}

int MethodClaimLight(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (sender && *sender) {
        if (st->verbose) printf("dbus: ClaimLight from %s\n", sender);
        st->light_claimers.insert(sender);
        UpdateLightStream(st);
    }
    return sd_bus_reply_method_return(m, "");
}

int MethodReleaseLight(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    const char* sender = sd_bus_message_get_sender(m);
    if (sender && *sender) {
        if (st->verbose) printf("dbus: ReleaseLight from %s\n", sender);
        st->light_claimers.erase(sender);
        UpdateLightStream(st);
    }
    return sd_bus_reply_method_return(m, "");
}

int MethodNoop(sd_bus_message* m, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(m, "");
}

// ---- D-Bus property getters ----

int PropHasAccelerometer(sd_bus*, const char*, const char*, const char*,
                         sd_bus_message* reply, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    int v = st->has_accel ? 1 : 0;
    return sd_bus_message_append(reply, "b", v);
}

int PropOrientation(sd_bus*, const char*, const char*, const char*,
                    sd_bus_message* reply, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    return sd_bus_message_append(reply, "s", st->orientation.c_str());
}

int PropTilt(sd_bus*, const char*, const char*, const char*,
             sd_bus_message* reply, void*, sd_bus_error*) {
    return sd_bus_message_append(reply, "s", "undefined");
}

int PropHasAmbientLight(sd_bus*, const char*, const char*, const char*,
                        sd_bus_message* reply, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    int v = st->has_light ? 1 : 0;
    return sd_bus_message_append(reply, "b", v);
}

int PropLightLevelUnit(sd_bus*, const char*, const char*, const char*,
                       sd_bus_message* reply, void*, sd_bus_error*) {
    return sd_bus_message_append(reply, "s", "lux");
}

int PropLightLevel(sd_bus*, const char*, const char*, const char*,
                   sd_bus_message* reply, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    return sd_bus_message_append(reply, "d", st->light_level);
}

int PropFalse(sd_bus*, const char*, const char*, const char*,
              sd_bus_message* reply, void*, sd_bus_error*) {
    int v = 0;
    return sd_bus_message_append(reply, "b", v);
}

int PropCompassHeading(sd_bus*, const char*, const char*, const char*,
                       sd_bus_message* reply, void*, sd_bus_error*) {
    return sd_bus_message_append(reply, "d", -1.0);
}

const sd_bus_vtable kCompassVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("HasCompass", "b", PropFalse, 0,
                    SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("CompassHeading", "d", PropCompassHeading, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("ClaimCompass", "", "", MethodNoop,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ReleaseCompass", "", "", MethodNoop,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

const sd_bus_vtable kSensorProxyVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("HasAccelerometer", "b", PropHasAccelerometer, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("AccelerometerOrientation", "s", PropOrientation, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("AccelerometerTilt", "s", PropTilt, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("HasAmbientLight", "b", PropHasAmbientLight, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("LightLevelUnit", "s", PropLightLevelUnit, 0,
                    SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("LightLevel", "d", PropLightLevel, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("HasProximity", "b", PropFalse, 0,
                    SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ProximityNear", "b", PropFalse, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("ClaimAccelerometer", "", "", MethodClaimAccelerometer,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ReleaseAccelerometer", "", "", MethodReleaseAccelerometer,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ClaimLight", "", "", MethodClaimLight,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ReleaseLight", "", "", MethodReleaseLight,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ClaimProximity", "", "", MethodNoop,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ReleaseProximity", "", "", MethodNoop,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

int OnNameOwnerChanged(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* st = static_cast<ProxyState*>(userdata);
    const char* name = nullptr;
    const char* old_owner = nullptr;
    const char* new_owner = nullptr;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
        return 0;
    if (new_owner && *new_owner == '\0' && old_owner && *old_owner != '\0') {
        if (st->accel_claimers.erase(old_owner) > 0) UpdateAccelStream(st);
        if (st->light_claimers.erase(old_owner) > 0) UpdateLightStream(st);
    }
    return 0;
}

bool DiscoverSensors(ProxyState* st) {
    std::string err;
    for (int attempt = 0; attempt < 30 && !g_stop; attempt++) {
        if (!st->has_accel) {
            std::vector<SscUid> uids;
            if (st->client.FindSensors("accel", &uids, &err) && !uids.empty()) {
                st->accel_uid = uids[0];
                st->has_accel = true;
                printf("gk3-sensor-proxy: found accel UID %016llx%016llx\n",
                       static_cast<unsigned long long>(st->accel_uid.high()),
                       static_cast<unsigned long long>(st->accel_uid.low()));
            }
        }
        if (!st->has_light) {
            std::vector<SscUid> uids;
            if (st->client.FindSensors("ambient_light", &uids, &err)) {
                for (const SscUid& u : uids) {
                    int64_t stream_type = -1;
                    std::string e;
                    // MUST pick stream_type == 0 (streaming); type 1 crashes SLPI.
                    if (st->client.GetIntAttribute(u, 16, &stream_type, &e) &&
                        stream_type == 0) {
                        st->light_uid = u;
                        st->has_light = true;
                        printf("gk3-sensor-proxy: found ambient_light (streaming) UID %016llx%016llx\n",
                               static_cast<unsigned long long>(st->light_uid.high()),
                               static_cast<unsigned long long>(st->light_uid.low()));
                        break;
                    }
                }
            }
        }
        if (st->has_accel && st->has_light) return true;
        sleep(2);
    }
    return st->has_accel || st->has_light;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);

    ProxyState st;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) {
            st.verbose = true;
        } else if (!strcmp(argv[i], "--rot-offset") && i + 1 < argc) {
            int deg = atoi(argv[++i]);
            if (deg == 90) st.rot_steps = 1;
            else if (deg == 180) st.rot_steps = 2;
            else if (deg == 270) st.rot_steps = 3;
            else st.rot_steps = 0;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("Usage: %s [-v] [--rot-offset 0|90|180|270]\n", argv[0]);
            return 0;
        }
    }

    std::string err;
    if (!st.client.Open(&err)) {
        fprintf(stderr, "gk3-sensor-proxy: SSC open failed: %s\n", err.c_str());
        return 1;
    }
    printf("gk3-sensor-proxy: SSC service 400 at node %u port %u, waiting...\n",
           st.client.service_node(), st.client.service_port());
    if (!st.client.WaitForService(60000, &err)) {
        fprintf(stderr, "gk3-sensor-proxy: SSC not ready: %s\n", err.c_str());
        return 1;
    }

    if (!DiscoverSensors(&st)) {
        fprintf(stderr, "gk3-sensor-proxy: no accel or ambient_light sensors found\n");
        return 1;
    }

    // Grab an initial sample before claiming the D-Bus name so desktop
    // compositors never see "undefined" orientation on startup.
    if (st.has_accel) {
        std::string e;
        if (st.client.EnableContinuous(st.accel_uid, st.accel_rate, &e)) {
            for (int tries = 0; tries < 5 && st.orientation == "undefined"; tries++) {
                std::vector<SscReport> reps;
                if (!st.client.ReadReports(&reps, 300, &e)) continue;
                for (const SscReport& rep : reps) {
                    if (rep.msg_id != gaokun3::kMsgReportMeasurement) continue;
                    SscAccelerometerResponse m;
                    if (m.ParseFromString(rep.payload) && m.acceleration_size() >= 3) {
                        HandleAccelSample(&st, m.acceleration(0),
                                          m.acceleration(1), m.acceleration(2));
                    }
                }
            }
            st.client.Disable(st.accel_uid, &e);
        }
    }

    int r = sd_bus_open_system(&st.bus);
    if (r < 0) {
        fprintf(stderr, "gk3-sensor-proxy: sd_bus_open_system failed: %s\n",
                strerror(-r));
        return 1;
    }

    r = sd_bus_add_object_vtable(st.bus, nullptr, kObjPath, kIface,
                                 kSensorProxyVtable, &st);
    if (r < 0) {
        fprintf(stderr, "gk3-sensor-proxy: add_object_vtable failed: %s\n",
                strerror(-r));
        return 1;
    }

    r = sd_bus_add_object_vtable(st.bus, nullptr, kCompassObjPath,
                                 kCompassIface, kCompassVtable, &st);
    if (r < 0) {
        fprintf(stderr, "gk3-sensor-proxy: add compass vtable failed: %s\n",
                strerror(-r));
        return 1;
    }

    r = sd_bus_match_signal(st.bus, nullptr, "org.freedesktop.DBus",
                            "/org/freedesktop/DBus", "org.freedesktop.DBus",
                            "NameOwnerChanged", OnNameOwnerChanged, &st);
    if (r < 0) {
        fprintf(stderr, "gk3-sensor-proxy: match NameOwnerChanged failed: %s\n",
                strerror(-r));
        return 1;
    }

    r = sd_bus_request_name(st.bus, kBusName, 0);
    if (r < 0) {
        fprintf(stderr, "gk3-sensor-proxy: request_name(%s) failed: %s\n",
                kBusName, strerror(-r));
        return 1;
    }

    printf("gk3-sensor-proxy: serving %s (accel=%d, light=%d, rot_offset=%d)\n",
           kBusName, st.has_accel ? 1 : 0, st.has_light ? 1 : 0,
           st.rot_steps * 90);

    while (!g_stop) {
        while ((r = sd_bus_process(st.bus, nullptr)) > 0) {}
        if (r < 0) {
            fprintf(stderr, "gk3-sensor-proxy: sd_bus_process error: %s\n",
                    strerror(-r));
            break;
        }

        struct pollfd pf[2];
        pf[0].fd = sd_bus_get_fd(st.bus);
        pf[0].events = static_cast<short>(sd_bus_get_events(st.bus));
        pf[0].revents = 0;

        pf[1].fd = st.client.fd();
        pf[1].events = POLLIN;
        pf[1].revents = 0;

        uint64_t usec = 0;
        int timeout_ms = 1000;
        if (sd_bus_get_timeout(st.bus, &usec) >= 0 && usec != UINT64_MAX) {
            uint64_t ms = usec / 1000;
            if (ms < static_cast<uint64_t>(timeout_ms))
                timeout_ms = static_cast<int>(ms);
        }

        int pr = poll(pf, 2, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (pf[1].revents & POLLIN) {
            std::vector<SscReport> reports;
            std::string ignore;
            if (st.client.ReadReports(&reports, 0, &ignore)) {
                for (const SscReport& rep : reports) {
                    if (rep.msg_id != gaokun3::kMsgReportMeasurement) continue;
                    SscAccelerometerResponse m;
                    if (!m.ParseFromString(rep.payload)) continue;
                    if (st.has_accel &&
                        rep.uid_low == st.accel_uid.low() &&
                        rep.uid_high == st.accel_uid.high() &&
                        m.acceleration_size() >= 3) {
                        HandleAccelSample(&st, m.acceleration(0),
                                          m.acceleration(1), m.acceleration(2));
                    } else if (st.has_light &&
                               rep.uid_low == st.light_uid.low() &&
                               rep.uid_high == st.light_uid.high() &&
                               m.acceleration_size() >= 1) {
                        HandleLightSample(&st, static_cast<double>(m.acceleration(0)));
                    }
                }
            }
        }
        if (pf[1].revents & (POLLERR | POLLHUP)) {
            fprintf(stderr, "gk3-sensor-proxy: QRTR socket error/hangup, exiting\n");
            break;
        }
    }

    if (st.accel_streaming) st.client.Disable(st.accel_uid, &err);
    if (st.light_streaming) st.client.Disable(st.light_uid, &err);
    if (st.bus) sd_bus_unref(st.bus);
    return 0;
}
