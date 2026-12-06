// Selfie Camera for Skyrim SE/AE (CommonLibSSE-NG + SKSE Menu Framework)
// Puts the camera in front of the player, as if they were filming themselves with a phone.
#include "PCH.h"
#include "SKSEMenuFramework.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>

namespace Selfie
{
    constexpr float kRad = 0.01745329252f;

    struct Settings {
        float distance = 95.f;     // game units in front of the face (~70 units = 1 metre)
        float height = 12.f;       // camera height above the head position
        float side = 0.f;          // left/right offset (negative = left)
        float fov = 75.f;          // 0 = leave game FOV alone
        float follow = 6.f;        // how quickly the camera follows
        float shake = 0.25f;       // handheld wobble in degrees (0 = steady)
        float lookHeight = 0.f;    // aim point: negative = lower than head, positive = higher
    } S;

    int g_key = 74;                       // numpad minus
    std::atomic<bool> g_running{ false }, g_toggleReq{ false }, g_stopReq{ false };
    std::atomic<int>  g_binding{ 0 };     // 1 = waiting for a key
    std::string g_status = "Stopped. Press Start (or Numpad -) to begin filming.";

    void SetStatus(const std::string& s) { g_status = s; }

    // -------------------------------------------------------------- helpers
    float Hash(std::uint32_t n) {
        n = (n << 13) ^ n;
        return 1.f - static_cast<float>((n * (n * n * 15731u + 789221u) + 1376312589u) & 0x7fffffffu) / 1073741824.f;
    }
    float Noise(float x, int seed) {
        const int i = static_cast<int>(std::floor(x));
        const float f = x - static_cast<float>(i);
        const float a = Hash(static_cast<std::uint32_t>(i + seed * 131));
        const float b = Hash(static_cast<std::uint32_t>(i + 1 + seed * 131));
        const float t = f * f * (3.f - 2.f * f);
        return a + (b - a) * t;
    }

    RE::NiPoint3 HeadPoint(RE::Actor* a)
    {
        if (auto* root = a->Get3D())
            if (auto* n = root->GetObjectByName("NPC Head [Head]")) return n->world.translate;
        auto p = a->GetPosition();
        p.z += a->GetHeight() * 0.95f;
        return p;
    }

    // -------------------------------------------------------------- camera
    struct Runtime {
        RE::NiPoint3 pos{};
        float yaw = 0.f, pitch = 0.f, clock = 0.f;
        bool hasPose = false, wasFree = false;
        float origFov = 0.f;
    } R;

    RE::FreeCameraState* FreeState()
    {
        auto* cam = RE::PlayerCamera::GetSingleton();
        if (!cam) return nullptr;
        return skyrim_cast<RE::FreeCameraState*>(cam->cameraStates[RE::CameraState::kFree].get());
    }

    std::chrono::steady_clock::time_point g_last = std::chrono::steady_clock::now();

    void Start()
    {
        auto* cam = RE::PlayerCamera::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!cam || !player || !player->Is3DLoaded()) { SetStatus("Load into the game first."); return; }
        R = Runtime{};
        R.wasFree = cam->IsInFreeCameraMode();
        if (!R.wasFree) cam->ToggleFreeCameraMode(false);   // false = do not freeze time
        R.origFov = cam->worldFOV;
        g_running = true;
        g_last = std::chrono::steady_clock::now();
        SetStatus("Filming. Press the hotkey again (or Stop) to restore your camera.");
    }

    void Stop()
    {
        auto* cam = RE::PlayerCamera::GetSingleton();
        g_running = false;
        if (cam) {
            if (R.origFov > 1.f) cam->worldFOV = R.origFov;
            if (cam->IsInFreeCameraMode() && !R.wasFree) cam->ToggleFreeCameraMode(false);
        }
        SetStatus("Stopped. Camera restored.");
    }

    void Tick()   // main thread, once per frame
    {
        if (g_stopReq.exchange(false) && g_running) Stop();
        if (g_toggleReq.exchange(false)) { if (g_running) Stop(); else Start(); }
        if (!g_running) return;

        auto* cam = RE::PlayerCamera::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!cam || !player || !player->Is3DLoaded() || !cam->IsInFreeCameraMode()) { Stop(); return; }

        const auto now = std::chrono::steady_clock::now();
        const float dt = std::min(std::chrono::duration<float>(now - g_last).count(), 0.1f);
        g_last = now;
        R.clock += dt;

        // Phone position: in front of the face, a little above, optionally off to one side.
        const RE::NiPoint3 head = HeadPoint(player);
        const float a = player->GetAngleZ();                    // heading, clockwise from +Y
        const RE::NiPoint3 fwd{ std::sin(a), std::cos(a), 0.f };
        const RE::NiPoint3 right{ std::cos(a), -std::sin(a), 0.f };
        const RE::NiPoint3 desired{ head.x + fwd.x * S.distance + right.x * S.side,
                                    head.y + fwd.y * S.distance + right.y * S.side,
                                    head.z + S.height };
        const RE::NiPoint3 aim{ head.x, head.y, head.z + S.lookHeight };

        const float k = R.hasPose ? 1.f - std::exp(-S.follow * dt) : 1.f;
        if (!R.hasPose) R.pos = desired;
        R.pos = { R.pos.x + (desired.x - R.pos.x) * k, R.pos.y + (desired.y - R.pos.y) * k,
                  R.pos.z + (desired.z - R.pos.z) * k };

        const RE::NiPoint3 d{ aim.x - R.pos.x, aim.y - R.pos.y, aim.z - R.pos.z };
        const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        if (len > 1.f) {
            const float wantYaw = std::atan2(d.x, d.y);
            const float wantPitch = -std::asin(std::clamp(d.z / len, -1.f, 1.f));  // Skyrim: positive pitch looks down
            if (!R.hasPose) { R.yaw = wantYaw; R.pitch = wantPitch; }
            else {
                float dy = wantYaw - R.yaw;
                while (dy >  3.14159265f) dy -= 6.2831853f;
                while (dy < -3.14159265f) dy += 6.2831853f;
                R.yaw += dy * k;
                R.pitch += (wantPitch - R.pitch) * k;
            }
            R.hasPose = true;
        }

        float yaw = R.yaw, pitch = R.pitch;
        if (S.shake > 0.f) {
            yaw   += Noise(R.clock * 0.9f, 3) * S.shake * kRad;
            pitch += Noise(R.clock * 0.7f, 7) * S.shake * kRad;
        }
        if (auto* fs = FreeState()) {
            fs->translation = R.pos;
            fs->rotation.x = pitch;   // VERIFY: if the view looks wrong, these two may be swapped
            fs->rotation.y = yaw;
        }
        if (S.fov > 1.f) cam->worldFOV = S.fov;
    }

    // -------------------------------------------------------------- hooks
    struct MainUpdateHook {
        static void Thunk() { func(); Tick(); }
        static inline REL::Relocation<decltype(Thunk)> func;
        static void Install()
        {
            REL::Relocation<std::uintptr_t> target{ REL::RelocationID(35565, 36564), REL::VariantOffset(0x748, 0xC26, 0x7EE) };
            SKSE::AllocTrampoline(14);
            func = SKSE::GetTrampoline().write_call<5>(target.address(), Thunk);
        }
    };

    class InputSink : public RE::BSTEventSink<RE::InputEvent*>
    {
    public:
        static InputSink* Get() { static InputSink s; return &s; }
        RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* events, RE::BSTEventSource<RE::InputEvent*>*) override
        {
            if (!events) return RE::BSEventNotifyControl::kContinue;
            for (auto* e = *events; e; e = e->next) {
                if (e->eventType != RE::INPUT_EVENT_TYPE::kButton) continue;
                auto* b = e->AsButtonEvent();
                if (!b || b->device != RE::INPUT_DEVICE::kKeyboard || !b->IsDown()) continue;
                const int key = static_cast<int>(b->GetIDCode());
                if (g_binding.load() == 1) {
                    if (key != 1) g_key = key;      // Esc cancels
                    g_binding = 0;
                    continue;
                }
                auto* ui = RE::UI::GetSingleton();
                if (ui && ui->IsMenuOpen(RE::Console::MENU_NAME)) continue;
                if (key == g_key) g_toggleReq = true;
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };
}

// ------------------------------------------------------------------ menu
namespace Menu
{
    using namespace ImGuiMCP;
    using namespace Selfie;

    std::string KeyName(int k)
    {
        if (k == 74) return "Numpad -";
        if (k == 78) return "Numpad +";
        if (k >= 71 && k <= 73) return "Numpad " + std::to_string(k - 64);   // 7 8 9
        if (k >= 75 && k <= 77) return "Numpad " + std::to_string(k - 71);   // 4 5 6
        if (k >= 79 && k <= 81) return "Numpad " + std::to_string(k - 78);   // 1 2 3
        if (k == 82) return "Numpad 0";
        return "Key " + std::to_string(k);
    }

    void __stdcall Render()
    {
        TextWrapped("%s", g_status.c_str());
        if (!g_running) { if (Button("Start filming")) g_toggleReq = true; }
        else            { if (Button("Stop and restore camera")) g_stopReq = true; }

        const bool waiting = g_binding.load() == 1;
        const std::string label = waiting ? std::string("Press a key... (Esc cancels)")
                                          : "Hotkey: " + KeyName(g_key) + " (click to change)";
        if (Button(label.c_str())) g_binding = waiting ? 0 : 1;

        Separator();
        SliderFloat("Distance from face", &S.distance, 30.f, 250.f);
        SliderFloat("Camera height", &S.height, -40.f, 60.f);
        SliderFloat("Left / right offset", &S.side, -60.f, 60.f);
        SliderFloat("Look-at height", &S.lookHeight, -40.f, 30.f);
        SliderFloat("Field of view (0 = game default)", &S.fov, 0.f, 120.f);
        SliderFloat("Follow smoothness", &S.follow, 1.f, 20.f);
        SliderFloat("Handheld shake", &S.shake, 0.f, 2.f);
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* m) {
        switch (m->type) {
        case SKSE::MessagingInterface::kInputLoaded:
            if (auto* dm = RE::BSInputDeviceManager::GetSingleton()) dm->AddEventSink(Selfie::InputSink::Get());
            break;
        case SKSE::MessagingInterface::kDataLoaded:
            if (SKSEMenuFramework::IsInstalled()) {
                SKSEMenuFramework::SetSection("Selfie Camera");
                SKSEMenuFramework::AddSectionItem("Settings", Menu::Render);
            } else {
                SKSE::log::warn("SKSE Menu Framework is not installed; the Selfie Camera menu will not appear.");
            }
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
        case SKSE::MessagingInterface::kNewGame:
            Selfie::g_stopReq = true;
            break;
        default: break;
        }
    });
    Selfie::MainUpdateHook::Install();
    return true;
}
