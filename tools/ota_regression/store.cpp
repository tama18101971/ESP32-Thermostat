#include "ota/ui_store.h"
#include <cassert>
#include <cstdio>

using namespace th::ota;

static Bytes package(char id) {
    // Only the container and the stored bytes are under test here.
    Bytes data(kUiHeaderSize);
    memcpy(data.data(), "THUI\x01\x01\x0b\x00\x01\x00\x01\x00", 12);
    data[12] = id;
    for (uint32_t i = 0; i < kFileCount; ++i) {
        Bytes payload(8192, id);
        if (i < 9) memcpy(payload.data(), "\x1f\x8b\x08", 3);
        data[36 + i * 40] = i;
        data[41 + i * 40] = 32;
        port::Sha256 hash;
        assert(hash.begin() && hash.add(payload.data(), payload.size()));
        assert(hash.finish(data.data() + 44 + i * 40));
        data.insert(data.end(), payload.begin(), payload.end());
    }
    return data;
}

static void install(UiStore& store, const Bytes& data, uint32_t now) {
    assert(store.start(data.size()));
    for (size_t i = 0; i < data.size(); i += 1021) {
        assert(store.write(data.data() + i, std::min(data.size() - i, size_t(1021)), true));
    }
    assert(store.finish(now));
}

int main() {
    auto& fs = LittleFS;
    UiStore store;
    const auto b = package('B');
    store.begin(true, 1);
    install(store, package('A'), 100);
    assert(store.commit("A", 200));
    const auto activeA = fs;

    install(store, b, 1000);
    fs.failRename = true;
    assert(!store.commit("B", 2000));
    store.begin(true, 1);
    assert(store.active().slot == Slot::A && !store.trial());

    fs = activeA;
    store.begin(true, 1);
    install(store, b, 1000);
    fs.failedReads = 1;
    assert(store.commit("B", 2000));
    assert(store.active().slot == Slot::B && !store.trial());
    store.begin(true, 1);
    assert(store.active().slot == Slot::B);

    fs = activeA;
    store.begin(true, 1);
    install(store, b, 1000);
    fs.failedReads = 10;
    assert(!store.commit("B", 2000));
    assert(!strcmp(store.error(), "ui_selection_unknown_reboot"));
    assert(!store.start(b.size()) && !store.select("A"));
    fs.failedReads = 0;
    store.begin(true, 1);
    assert(store.active().slot == Slot::B && store.start(b.size()));
    store.abort();

    fs = activeA;
    store.begin(true, 1);
    fs.occupied = fs.totalBytes() - fs.usedBytes() - 144 * 1024;
    assert(store.start(b.size()));
    assert(store.write(b.data(), b.size() - 1000, true));
    store.abort();
    store.begin(true, 1);
    install(store, b, 1001);
    store.expire(1000);
    assert(store.trial());
    store.expire(121001);
    assert(!store.trial() && store.active().slot == Slot::A);

    assert(store.verifyActive());
    fs.files["/ui_a/app.js.gz"][50] ^= 1;
    assert(!store.verifyActive());
    fs = activeA;
    fs.remove("/ui_a/index.html.gz");
    assert(!store.verifyActive());
    // A legacy installation is the only fallback until two releases are committed.
    fs = {};
    for (size_t i = 0; i < kFileCount; ++i) {
        Bytes file(32, 'L');
        if (i < 9) memcpy(file.data(), "\x1f\x8b\x08", 3);
        fs.files[std::string("/") + kUiFiles[i]] = file;
    }
    const char script[] = "const UI_VERSION = '6.2.12';";
    fs.files["/app.js"] = Bytes(script, script + sizeof(script));
    fs.files["/index.html"] = {'H'};
    fs.files["/custom.txt"] = {'x'};
    store.begin(true, 1);
    assert(store.active().slot == Slot::Legacy);
    install(store, package('A'), 100);
    assert(store.commit("A", 200));
    assert(!store.retireLegacy() && fs.exists("/app.js"));
    install(store, b, 300);
    assert(!store.retireLegacy());
    assert(store.trialRemaining(1300) == 119000 && !store.cancelTrial("A"));
    assert(store.cancelTrial("B") && !store.trial() && store.active().slot == Slot::A);
    assert(!store.commit("B", 1400) && !store.retireLegacy());
    install(store, b, 300);
    assert(store.commit("B", 400));
    store.begin(true, 1);
    fs.files["/ui_a/app.js.gz"][10] ^= 1;
    assert(!store.retireLegacy() && fs.exists("/app.js"));
    fs.files["/ui_a/app.js.gz"][10] ^= 1;
    fs.failRemove = "/app.js";
    assert(!store.retireLegacy() && fs.exists("/app.js"));
    store.begin(true, 1);
    assert(store.active().slot == Slot::B && store.legacy().slot == Slot::None);
    fs.failRemove.clear();
    assert(store.retireLegacy() && !fs.exists("/app.js") && !fs.exists("/index.html"));
    assert(fs.exists("/custom.txt") && !fs.exists("/favicon.ico"));
    assert(store.legacy().slot == Slot::None);
    store.begin(true, 1);
    assert(store.active().slot == Slot::B && store.select("A"));
    assert(!store.select("6.2.12"));
    puts("A/B regression checks passed");
}
