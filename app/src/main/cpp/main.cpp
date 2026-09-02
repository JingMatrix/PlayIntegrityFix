#include <android/log.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <map>
#include "zygisk.hpp"
#include "dobby.h"
#include "json.hpp"

#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, "zygisk-PIF", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "zygisk-PIF", __VA_ARGS__)

#define TS_PATH "/data/adb/modules/tricky_store"
#define TEE_PATH "/data/adb/modules/teesim"

#define DEFAULT_JSON "/data/adb/modules/playintegrityfix/pif.json"
#define CUSTOM_JSON_FORK "/data/adb/modules/playintegrityfix/custom.pif.json"
#define CUSTOM_JSON "/data/adb/pif.json"

static ssize_t xread(int fd, void *buffer, size_t count_to_read) {
    ssize_t total_read = 0;
    char *current_buf = static_cast<char *>(buffer);
    size_t remaining_bytes = count_to_read;

    while (remaining_bytes > 0) {
        ssize_t ret = TEMP_FAILURE_RETRY(read(fd, current_buf, remaining_bytes));

        if (ret < 0) {
            return -1;
        }

        if (ret == 0) {
            break;
        }

        current_buf += ret;
        total_read += ret;
        remaining_bytes -= ret;
    }

    return total_read;
}

static ssize_t xwrite(int fd, const void *buffer, size_t count_to_write) {
    ssize_t total_written = 0;
    const char *current_buf = static_cast<const char *>(buffer);
    size_t remaining_bytes = count_to_write;

    while (remaining_bytes > 0) {
        ssize_t ret = TEMP_FAILURE_RETRY(write(fd, current_buf, remaining_bytes));

        if (ret < 0) {
            return -1;
        }

        if (ret == 0) {
            break;
        }

        current_buf += ret;
        total_written += ret;
        remaining_bytes -= ret;
    }

    return total_written;
}

#ifdef NDEBUG
static bool DEBUG = false;
#else
static bool DEBUG = true;
#endif
// Empty means "whatever the device says". Setting DEVICE_INITIAL_SDK_INT in
// pif.json is the legacy trick of claiming the device shipped before hardware
// attestation existed; it is an override, not a default, because no fingerprint
// says when the device it names first shipped.
static std::string DEVICE_INITIAL_SDK_INT;

static std::string systemProp(const char *name) {
    char value[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, value) > 0) return value;
    return {};
}

// Partitions whose properties describe the device itself. ro.system is missing
// on purpose: on a Pixel it holds a generic system image and gets its own
// values further down.
static constexpr const char *DEVICE_PARTITIONS[] = {
        "bootimage", "odm", "product", "system_ext", "vendor", "vendor_dlkm",
};

// The exact properties we answer differently, and what we answer. Matching on a
// suffix cannot express this mapping, and the attached Pixel 6 (oriole, Android
// 17 canary ZP11.260717.006) shows both ways that breaks:
//
//   ro.build.fingerprint         google/oriole_beta/oriole:CANARY/ZP11.260717.006/16004061:user/release-keys
//   ro.system.build.fingerprint  google/generic_system_google/generic:CANARY/ZP11.260717.006/16004061:user/release-keys
//
// The system partition is a generic system image and says so, both there and in
// ro.product.system.{name,device,model}, while odm, product, system_ext, vendor
// and vendor_dlkm all name the device. Rewriting every *.build.fingerprint with
// one value describes a Pixel that has never shipped.
//
//   ro.product.first_api_level   31
//   ro.vendor.api_level          31
//   ro.board.api_level           202704
//   ro.llndk.api_level           202704
//
// All four end in "api_level", only the first is the launch SDK that
// Build.VERSION.DEVICE_INITIAL_SDK_INT reads, and the last two are not even
// counted on the same scale.
static std::map<std::string, std::string, std::less<>> PROPS;

typedef void (*T_Callback)(void *, const char *, const char *, uint32_t);

static T_Callback o_callback = nullptr;

static void modify_callback(void *cookie, const char *name, const char *value, uint32_t serial) {

    if (!cookie || !name || !value || !o_callback) return;

    const char *oldValue = value;

    std::string_view prop(name);

    if (prop == "init.svc.adbd") {
        value = "stopped";
    } else if (prop == "sys.usb.state") {
        value = "mtp";
    } else if (auto it = PROPS.find(prop); it != PROPS.end()) {
        value = it->second.c_str();
    }

    if (strcmp(oldValue, value) == 0) {
        LOGD("[%s]: %s (unchanged)", name, oldValue);
    } else {
        LOGD("[%s]: %s -> %s", name, oldValue, value);
    }

    return o_callback(cookie, name, value, serial);
}

static void (*o_system_property_read_callback)(prop_info *, T_Callback, void *) = nullptr;

static void my_system_property_read_callback(prop_info *pi, T_Callback callback, void *cookie) {
    if (pi && callback && cookie) o_callback = callback;
    return o_system_property_read_callback(pi, modify_callback, cookie);
}

static bool doHook() {
    void *ptr = DobbySymbolResolver(nullptr, "__system_property_read_callback");

    if (ptr && DobbyHook(ptr, (void *) my_system_property_read_callback,
                         (void **) &o_system_property_read_callback) == 0) {
        LOGD("hook __system_property_read_callback successful at %p", ptr);
        return true;
    }

    LOGE("hook __system_property_read_callback failed!");
    return false;
}

class PlayIntegrityFix : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *_api, JNIEnv *_env) override {
        this->api = _api;
        this->env = _env;
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {

        std::string dir, name;

        auto rawDir = env->GetStringUTFChars(args->app_data_dir, nullptr);

        if (rawDir) {
            dir = rawDir;
            env->ReleaseStringUTFChars(args->app_data_dir, rawDir);
        }

        auto rawName = env->GetStringUTFChars(args->nice_name, nullptr);

        if (rawName) {
            name = rawName;
            env->ReleaseStringUTFChars(args->nice_name, rawName);
        }

        bool isGms = dir.ends_with("/com.google.android.gms");
        bool isGmsUnstable = isGms && name == "com.google.android.gms.unstable";

        if (!isGms) {
            api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        api->setOption(zygisk::FORCE_DENYLIST_UNMOUNT);

        if (!isGmsUnstable) {
            api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        int fd = api->connectCompanion();

        size_t jsonSize = 0;
        std::string jsonStr;

        xread(fd, &jsonSize, sizeof(size_t));

        if (jsonSize > 0) {
            jsonStr.resize(jsonSize);
            jsonSize = xread(fd, jsonStr.data(), jsonSize);
            json = nlohmann::json::parse(jsonStr, nullptr, false, true);
        }

        // Anything but an object is no configuration at all: a malformed file
        // parses to a discarded value, which is not empty and cannot be
        // iterated, so normalise it away before anyone looks at it.
        if (!json.is_object()) {
            if (jsonSize > 0) LOGE("Couldn't parse json, ignoring it");
            json = nlohmann::json::object();
        }

        bool teeBackend = false;
        xread(fd, &teeBackend, sizeof(bool));

        close(fd);

        LOGD("PIF built " __DATE__ " " __TIME__ ": %zu bytes of json for %s", jsonSize, name.c_str());

        parseJSON();

        if (teeBackend) {
            LOGD("TrickyStore or TEESimulator detected, standing down property spoofing");
            spoofProps = false;
        }
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *args) override {
        // Nothing to spoof: no json at all, the shipped placeholder that stands
        // in for one the user never configured, or a json that only turned
        // spoofing off, e.g. because the device already runs the build we
        // would otherwise fake.
        if (json.empty()) {
            dlclose();
            return;
        }

        // The device may already report everything the json asks for, typically
        // because it runs the very build we picked. Faking what is already true
        // buys nothing and leaves a second, contradictable layer behind, so in
        // that case stand down entirely instead of hooking property reads.
        if (UpdateBuildFields() == 0) {
            LOGD("Device already reports the spoofed build, standing down");
            json.clear();
            dlclose();
            return;
        }

        if (spoofProps) {
            if (!doHook()) {
                dlclose();
            }
        } else {
            dlclose();
        }

        json.clear();
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs *args) override {
        api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

private:
    zygisk::Api *api = nullptr;
    JNIEnv *env = nullptr;
    nlohmann::json json;
    bool spoofProps = true;

    void dlclose() {
        LOGD("dlclose zygisk lib");
        api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void parseJSON() {
        if (json.empty()) return;

        if (json.contains("DEVICE_INITIAL_SDK_INT")) {
            if (json["DEVICE_INITIAL_SDK_INT"].is_string()) {
                DEVICE_INITIAL_SDK_INT = json["DEVICE_INITIAL_SDK_INT"].get<std::string>();
            } else if (json["DEVICE_INITIAL_SDK_INT"].is_number_integer()) {
                DEVICE_INITIAL_SDK_INT = std::to_string(json["DEVICE_INITIAL_SDK_INT"].get<int>());
            } else {
                LOGE("Couldn't parse DEVICE_INITIAL_SDK_INT value!");
            }
            json.erase("DEVICE_INITIAL_SDK_INT");
        }

        if (json.contains("spoofProps") && json["spoofProps"].is_boolean()) {
            spoofProps = json["spoofProps"].get<bool>();
            json.erase("spoofProps");
        }

        if (json.contains("DEBUG") && json["DEBUG"].is_boolean()) {
            DEBUG = json["DEBUG"].get<bool>();
            json.erase("DEBUG");
        }

        if (json.contains("FINGERPRINT") && json["FINGERPRINT"].is_string()) {
            std::string fingerprint = json["FINGERPRINT"].get<std::string>();

            std::vector<std::string> vector;
            auto parts = fingerprint | std::views::split('/');

            for (const auto &part: parts) {
                auto subParts = std::string(part.begin(), part.end()) | std::views::split(':');
                for (const auto &subPart: subParts) {
                    vector.emplace_back(subPart.begin(), subPart.end());
                }
            }

            if (vector.size() == 8) {
                // A value the user spelled out wins over the one we read off the
                // fingerprint: they know their target, we are only unpacking a string.
                auto fill = [this](const char *key, const std::string &value) {
                    if (!json.contains(key)) json[key] = value;
                };

                fill("BRAND", vector[0]);
                fill("PRODUCT", vector[1]);
                fill("DEVICE", vector[2]);
                fill("ID", vector[4]);
                fill("INCREMENTAL", vector[5]);
                fill("TYPE", vector[6]);
                fill("TAGS", vector[7]);

                // Build.DISPLAY is the build id again on a Pixel user build, and
                // ro.build.description spells the same values out; spoofing the id
                // while leaving these two behind is a contradiction inside the very
                // process we are dressing up.
                fill("DISPLAY", vector[4]);

                // The fourth field is release_or_codename, not release. The attached
                // canary Pixel puts CANARY there while ro.build.version.release reads
                // 17, so a codename must not land in Build.VERSION.RELEASE: it would
                // contradict the very property that field is read from. Only a
                // numeric one is both, and for the rest the release number cannot be
                // derived from the fingerprint at all - action.sh knows it and passes
                // it as RELEASE.
                fill("RELEASE_OR_CODENAME", vector[3]);

                // Build.VERSION.RELEASE_OR_CODENAME is not a value of its own: it
                // is CODENAME, or RELEASE once CODENAME reads REL. Claiming CANARY
                // for one and REL for the other describes a platform that cannot
                // exist, so the two are decided together.
                if (vector[3].find_first_not_of("0123456789.") == std::string::npos) {
                    fill("RELEASE", vector[3]);
                    fill("CODENAME", "REL");
                } else {
                    fill("CODENAME", vector[3]);
                }
            } else {
                // Leaving it in json would write the malformed string straight into
                // Build.FINGERPRINT, contradicting every field we did not derive.
                LOGE("Error parsing fingerprint values!");
                json.erase("FINGERPRINT");
            }
        }

        buildPropMap();
    }

    // Which value belongs on which property is decided here, once, from the
    // configuration - see the comment on PROPS for why this cannot be a set of
    // suffix tests.
    void buildPropMap() {
        PROPS.clear();

        auto get = [this](const char *key) -> std::string {
            auto it = json.find(key);
            if (it == json.end() || !it->is_string()) return {};
            return it->get<std::string>();
        };

        const std::string brand = get("BRAND"), product = get("PRODUCT"), device = get("DEVICE"),
                model = get("MODEL"), manufacturer = get("MANUFACTURER"), id = get("ID"),
                incremental = get("INCREMENTAL"), type = get("TYPE"), tags = get("TAGS"),
                release = get("RELEASE"), codename = get("RELEASE_OR_CODENAME"),
                buildCodename = get("CODENAME"), fingerprint = get("FINGERPRINT"),
                securityPatch = get("SECURITY_PATCH");

        // A value we do not have is one we cannot improve on: leave the property
        // out of the map and the device answers it itself.
        auto set = [](const std::string &name, const std::string &value) {
            if (!value.empty()) PROPS[name] = value;
        };

        // What one build looks like from any partition. The reference device
        // reports these six identically under ro.build.*, ro.odm.*, ro.product.*,
        // ro.system.*, ro.system_ext.*, ro.vendor.* and ro.vendor_dlkm.*, so they
        // are the part that really is partition-independent.
        auto buildProps = [&](const std::string &prefix) {
            set(prefix + "build.id", id);
            set(prefix + "build.tags", tags);
            set(prefix + "build.type", type);
            set(prefix + "build.version.incremental", incremental);
            set(prefix + "build.version.release", release);
            set(prefix + "build.version.release_or_codename", codename);
        };

        // Who the build was made for. Every partition but system names the device.
        auto productProps = [&](const std::string &infix, const std::string &name,
                                const std::string &dev, const std::string &mdl) {
            set("ro.product." + infix + "brand", brand);
            set("ro.product." + infix + "manufacturer", manufacturer);
            set("ro.product." + infix + "name", name);
            set("ro.product." + infix + "device", dev);
            set("ro.product." + infix + "model", mdl);
        };

        buildProps("ro.");
        productProps("", product, device, model);

        set("ro.build.fingerprint", fingerprint);
        set("ro.build.display.id", get("DISPLAY"));
        set("ro.build.version.security_patch", securityPatch);

        // The remaining spellings of the same release. The reference device shows
        // all three agreeing - codename, all_codenames and
        // release_or_preview_display all read CANARY next to release 17 - and a
        // shipped build has them read REL, REL and the release number.
        set("ro.build.version.codename", buildCodename);
        set("ro.build.version.all_codenames", buildCodename);
        set("ro.build.version.release_or_preview_display", codename);

        // ro.build.flavor and ro.build.description restate the fingerprint in the
        // shapes the build system writes them: <product>-<type>, and that followed
        // by the release, id, incremental and tags. Neither was spoofed before, and
        // either one alone gives away every value the fingerprint just claimed.
        if (!product.empty() && !type.empty()) {
            const std::string flavor = product + "-" + type;
            set("ro.build.flavor", flavor);
            set("ro.build.description",
                flavor + " " + codename + " " + id + " " + incremental + " " + tags);
        }

        // Build.VERSION.DEVICE_INITIAL_SDK_INT reads this property and no other,
        // and the honest answer is the one the device already gives. It is put in
        // the map rather than left out of it so the log says what GMS was told,
        // and so an explicit DEVICE_INITIAL_SDK_INT reads as the override it is:
        // a Pixel 6 that reports 21 here contradicts the model it claims, which
        // really did launch on 31.
        set("ro.product.first_api_level",
            DEVICE_INITIAL_SDK_INT.empty() ? systemProp("ro.product.first_api_level")
                                           : DEVICE_INITIAL_SDK_INT);

        // Attestation is told the shipping product, so a beta build names the
        // stable one here: oriole_beta reports oriole.
        std::string attestation = product;
        if (attestation.ends_with("_beta")) attestation.resize(attestation.size() - 5);
        set("ro.product.name_for_attestation", attestation);

        for (const char *partition: DEVICE_PARTITIONS) {
            const std::string prefix = std::string("ro.") + partition + ".";
            buildProps(prefix);
            set(prefix + "build.fingerprint", fingerprint);
            set(prefix + "build.security_patch", securityPatch);
            productProps(std::string(partition) + ".", product, device, model);
        }

        // The system partition. A Pixel ships the generic system image there and
        // names it as such; claiming otherwise would be the one inconsistency a
        // stock device never shows. Any other brand builds system for the device,
        // so it keeps the device identity.
        std::string systemProduct = product, systemDevice = device, systemModel = model,
                systemFingerprint = fingerprint;

        if (brand == "google" && !fingerprint.empty()) {
            systemProduct = "generic_system_google";
            systemDevice = "generic";
            systemModel = "Generic System";
            systemFingerprint = brand + "/" + systemProduct + "/" + systemDevice + ":" + codename +
                                "/" + id + "/" + incremental + ":" + type + "/" + tags;
        }

        buildProps("ro.system.");
        set("ro.system.build.fingerprint", systemFingerprint);
        productProps("system.", systemProduct, systemDevice, systemModel);

        LOGD("buildPropMap: %zu properties", PROPS.size());

        if (DEBUG) {
            for (const auto &[name, value]: PROPS) LOGD("  %s = %s", name.c_str(), value.c_str());
        }
    }

    // Returns how many fields actually had to be changed.
    size_t UpdateBuildFields() {
        jclass buildClass = env->FindClass("android/os/Build");
        jclass versionClass = env->FindClass("android/os/Build$VERSION");
        size_t changed = 0;

        LOGD("UpdateBuildFields: begin, %zu entries", json.size());

        for (auto &[key, val]: json.items()) {
            if (!val.is_string()) continue;

            const char *fieldName = key.c_str();

            // A field has to be written through the class that declares it. Recent ART
            // validates the jfieldID against the class passed to SetStaticObjectField and
            // aborts the process when they disagree ("Direct field pointer ... not found
            // in hierarchy of class java.lang.Class<android.os.Build>"), so RELEASE,
            // INCREMENTAL and SECURITY_PATCH must go to Build$VERSION, not to Build.
            jclass declaringClass = buildClass;
            jfieldID fieldID = env->GetStaticFieldID(buildClass, fieldName, "Ljava/lang/String;");

            if (env->ExceptionCheck()) {
                env->ExceptionClear();

                declaringClass = versionClass;
                fieldID = env->GetStaticFieldID(versionClass, fieldName, "Ljava/lang/String;");

                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    continue;
                }
            }

            if (fieldID == nullptr) continue;

            std::string str = val.get<std::string>();
            const char *value = str.c_str();
            const char *className = declaringClass == versionClass ? "Build$VERSION" : "Build";

            bool known = false;
            std::string current = FieldValue(declaringClass, fieldID, known);

            // Every write is announced before it happens: should ART abort the
            // process over one of them, the last line in the log names the field,
            // the class it was resolved on and the id we handed to JNI.
            LOGD("%s.%s: id=%p current=%s'%s' target='%s'", className, fieldName, fieldID,
                 known ? "" : "(unreadable)", current.c_str(), value);

            if (known && current == str) continue;

            jstring jValue = env->NewStringUTF(value);

            env->SetStaticObjectField(declaringClass, fieldID, jValue);
            env->DeleteLocalRef(jValue);

            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                LOGE("%s.%s: write threw, left alone", className, fieldName);
                continue;
            }

            changed++;
            LOGD("%s.%s: written", className, fieldName);
        }

        LOGD("UpdateBuildFields: done, %zu changed", changed);

        return changed;
    }

    // Current value of a static string field. Reading the field rather than the
    // property avoids PROP_VALUE_MAX truncation, and lets us leave alone a field
    // that already holds what we were going to write.
    std::string FieldValue(jclass clazz, jfieldID fieldID, bool &known) {
        std::string value;
        known = false;

        auto current = (jstring) env->GetStaticObjectField(clazz, fieldID);

        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return value;
        }

        if (current == nullptr) return value;

        if (const char *raw = env->GetStringUTFChars(current, nullptr)) {
            value = raw;
            known = true;
            env->ReleaseStringUTFChars(current, raw);
        }

        env->DeleteLocalRef(current);

        return value;
    }
};

static std::vector<char> readFile(const char *path) {
    FILE *file = fopen(path, "rb");

    if (!file) return {};

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);

    std::vector<char> vector(size);
    fread(vector.data(), 1, size, file);

    fclose(file);

    return vector;
}

static void companion(int fd) {

    std::vector<char> json;

    // /data/adb/pif.json is the user's own configuration and a fork may drop a
    // custom.pif.json next to the module; the module's own pif.json is only a
    // placeholder unless somebody deliberately filled it in, and an empty one
    // reads as "nothing configured" on the other side.
    if (std::filesystem::exists(CUSTOM_JSON)) {
        json = readFile(CUSTOM_JSON);
    } else if (std::filesystem::exists(CUSTOM_JSON_FORK)) {
        json = readFile(CUSTOM_JSON_FORK);
    } else if (std::filesystem::exists(DEFAULT_JSON)) {
        json = readFile(DEFAULT_JSON);
    }

    size_t jsonSize = json.size();

    xwrite(fd, &jsonSize, sizeof(size_t));

    if (jsonSize > 0) {
        xwrite(fd, json.data(), jsonSize);
    }

    auto moduleActive = [](const std::string &path) {
        return std::filesystem::exists(path) &&
               !std::filesystem::exists(path + "/disable") &&
               !std::filesystem::exists(path + "/remove");
    };
    // A hardware-attestation backend (TrickyStore or TEESimulator) already
    // provides a valid keystore verdict, so PIF stands down its property
    // spoofing to avoid a redundant, detectable layer on top of it.
    bool teeBackend = moduleActive(TS_PATH) || moduleActive(TEE_PATH);
    xwrite(fd, &teeBackend, sizeof(bool));
}

REGISTER_ZYGISK_MODULE(PlayIntegrityFix)

REGISTER_ZYGISK_COMPANION(companion)
