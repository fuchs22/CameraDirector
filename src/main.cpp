// Camera Director for Skyrim SE/AE - CommonLibSSE-NG + SKSE Menu Framework
// Port of the core ideas of the VaM Camera Director plugin.
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"
#include "SKSEMenuFramework.h"   // from the SKSE Menu Framework repo (ImGuiMCP namespace)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <random>

using namespace std::literals;

namespace Director
{
    // ---------------------------------------------------------------- data
    enum Shot { Wide, Medium, CloseUp, Orbit, High, Low, ShotCount };
    constexpr const char* ShotNames[] = { "Wide", "Medium", "Close-up", "Orbit", "High angle", "Low angle" };

    struct BodyPart { const char* label; const char* node; float fallbackHeight; bool enabled; float priority; };
    // Node names are the vanilla skeleton. Add more rows for custom skeleton nodes.
    BodyPart Bodies[] = {
        { "Head / face", "NPC Head [Head]",   1.00f, true,  3.f },
        { "Neck",        "NPC Neck [Neck]",   0.92f, false, 1.f },
        { "Chest",       "NPC Spine2 [Spn2]", 0.78f, true,  3.f },
        { "Abdomen",     "NPC Spine [Spn0]",  0.62f, false, 1.f },
        { "Hips",        "NPC Pelvis [Pelv]", 0.52f, true,  1.f },
        { "Left thigh",  "NPC L Thigh [LThg]",0.40f, false, 1.f },
        { "Right thigh", "NPC R Thigh [RThg]",0.40f, false, 1.f },
        { "Left foot",   "NPC L Foot [Lft ]", 0.05f, false, 1.f },
        { "Right foot",  "NPC R Foot [Rft ]", 0.05f, false, 1.f },
    };
    constexpr int BodyCount = sizeof(Bodies) / sizeof(Bodies[0]);

    // Settings (written by the menu/render thread, read by the main thread; plain floats are fine here)
    struct Settings {
        bool  autoCuts = true, avoidObstacles = true, orbitEnabled = true, shake = true;
        float minDuration = 4.f, maxDuration = 8.f;
        float minDist = 0.85f, maxDist = 1.25f;
        float orbitSpeed = 8.f;          // deg/s
        float verticalVariation = 30.f;  // deg
        float tracking = 6.f;            // response
        float shakeDeg = 0.15f;
        float clearance = 12.f;          // game units (~metres * 70)
        float fov = 0.f;                 // 0 = leave untouched
        float frontCorrection = 0.f;
    } S;

    struct ActorEntry { RE::ActorHandle handle; std::string name; bool included = false; };
    std::mutex            g_lock;
    std::vector<ActorEntry> g_actors;     // snapshot for the menu
    std::atomic<bool>     g_refreshReq{ false }, g_startReq{ false }, g_stopReq{ false }, g_nextReq{ false };
    std::atomic<bool>     g_running{ false };
    std::string           g_status = "Stopped. Pick actors, then Start.";

    void SetStatus(std::string s) { std::lock_guard l(g_lock); g_status = std::move(s); }

    // ------------------------------------------------------------- runtime
    std::mt19937 rng{ std::random_device{}() };
    float Rand(float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); }

    struct Runtime {
        RE::ActorHandle subject;
        int   body = 0, shot = -1;
        float yaw = 0, elevation = 0, distScale = 1, orbitDir = 1;
        float timeLeft = 0, noise = 0;
        RE::NiPoint3 camPos{}, focus{};
        float camYaw = 0, camPitch = 0;
        bool  hasPose = false, wasFreeBefore = false;
    } R;

    using Clock = std::chrono::steady_clock;
    Clock::time_point g_last = Clock::now();

    RE::NiPoint3 BodyPoint(RE::Actor* a, int idx)
    {
        auto& b = Bodies[idx];
        if (auto* root = a->Get3D())
            if (auto* n = root->GetObjectByName(b.node)) return n->world.translate;
        auto p = a->GetPosition();
        p.z += a->GetHeight() * b.fallbackHeight;
        return p;
    }

    int WeightedBody()
    {
        float total = 0;
        for (auto& b : Bodies) if (b.enabled) total += b.priority;
        if (total <= 0) return -1;
        float r = Rand(0, total);
        for (int i = 0; i < BodyCount; ++i) {
            if (!Bodies[i].enabled) continue;
            if ((r -= Bodies[i].priority) <= 0) return i;
        }
        return -1;
    }

    // Returns hit fraction (1 = clear) of a ray from -> to in game units.
    float Raycast(const RE::NiPoint3& from, const RE::NiPoint3& to)
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* cell = player ? player->GetParentCell() : nullptr;
        auto* world = cell ? cell->GetbhkWorld() : nullptr;
        if (!world) return 1.f;
        const float scale = RE::bhkWorld::GetWorldScale();
        RE::bhkPickData pick;
        pick.rayInput.from = { from.x * scale, from.y * scale, from.z * scale, 0.f };
        pick.rayInput.to   = { to.x * scale,   to.y * scale,   to.z * scale,   0.f };
        pick.rayInput.filterInfo = RE::bhkCollisionFilter::GetSingleton()->GetNewSystemGroup() << 16 |
                                   static_cast<std::uint32_t>(RE::COL_LAYER::kLOS);
        if (world->PickObject(pick) && pick.rayOutput.HasHit()) return pick.rayOutput.hitFraction;
        return 1.f;
    }

    void Pose(RE::Actor* a, int body, int shot, float yaw, float elev, float dist, RE::NiPoint3& focus, RE::NiPoint3& pos)
    {
        focus = BodyPoint(a, body);
        const float scale = std::clamp(a->GetHeight() / 128.f, 0.5f, 2.f);   // ~128 units = average human
        float d = 200.f, up = 15.f;                                         // game units
        switch (shot) {
            case Wide:    d = 400.f; break;
            case Medium:  d = 215.f; break;
            case CloseUp: d = 90.f;  up = 3.f; break;
            case Orbit:   d = 260.f; up = 28.f; break;
            case High:    d = 235.f; up = 150.f; break;
            case Low:     d = 235.f; up = -65.f; break;
        }
        const float baseYaw = a->GetAngleZ() + (yaw + S.frontCorrection) * 0.0174533f;
        const float pitch = elev * 0.0174533f;
        const float radius = std::sqrt(d * d + up * up) * scale * dist;
        // Skyrim: yaw measured clockwise from +Y.
        RE::NiPoint3 dir{ std::sin(baseYaw) * std::cos(pitch), std::cos(baseYaw) * std::cos(pitch), std::sin(pitch) };
        pos = { focus.x + dir.x * radius, focus.y + dir.y * radius, focus.z + dir.z * radius };
    }

    bool ClearPosition(const RE::NiPoint3& focus, RE::NiPoint3& pos)
    {
        if (!S.avoidObstacles) return true;
        const float full = std::sqrt((pos.x-focus.x)*(pos.x-focus.x) + (pos.y-focus.y)*(pos.y-focus.y) + (pos.z-focus.z)*(pos.z-focus.z));
        if (full < 20.f) return false;
        const float f = Raycast(focus, pos);
        const float avail = std::max(0.f, f * full - S.clearance);
        if (avail < std::max(25.f, full * 0.55f)) return false;
        const float k = avail / full;
        pos = { focus.x + (pos.x-focus.x)*k, focus.y + (pos.y-focus.y)*k, focus.z + (pos.z-focus.z)*k };
        return true;
    }

    RE::FreeCameraState* FreeState()
    {
        auto* cam = RE::PlayerCamera::GetSingleton();
        if (!cam) return nullptr;
        return skyrim_cast<RE::FreeCameraState*>(cam->cameraStates[RE::CameraState::kFree].get());
    }

    void ApplyPose(const RE::NiPoint3& pos, const RE::NiPoint3& focus, float dt, bool snap)
    {
        RE::NiPoint3 d{ focus.x - pos.x, focus.y - pos.y, focus.z - pos.z };
        const float len = std::sqrt(d.x*d.x + d.y*d.y + d.z*d.z);
        if (len < 1.f) return;
        float wantYaw = std::atan2(d.x, d.y);
        float wantPitch = -std::asin(std::clamp(d.z / len, -1.f, 1.f));    // Skyrim: positive pitch looks down
        if (snap || !R.hasPose) { R.camYaw = wantYaw; R.camPitch = wantPitch; }
        else {
            const float k = 1.f - std::exp(-S.tracking * dt);
            float dy = wantYaw - R.camYaw;
            while (dy >  3.14159265f) dy -= 6.2831853f;
            while (dy < -3.14159265f) dy += 6.2831853f;
            R.camYaw += dy * k;
            R.camPitch += (wantPitch - R.camPitch) * k;
        }
        float yaw = R.camYaw, pitch = R.camPitch;
        if (S.shake && S.shakeDeg > 0.f) {
            const float amp = S.shakeDeg * 0.0174533f;
            yaw   += std::sin(R.noise * 1.7f) * 0.5f * amp + std::sin(R.noise * 0.63f + 2.f) * 0.5f * amp;
            pitch += std::sin(R.noise * 1.3f + 1.f) * 0.5f * amp + std::sin(R.noise * 0.51f) * 0.5f * amp;
        }
        if (auto* fs = FreeState()) {
            fs->translation = pos;
            fs->rotation.x = pitch;     // VERIFY against your CommonLibSSE-NG version
            fs->rotation.y = yaw;
        }
        if (S.fov > 1.f)
            if (auto* cam = RE::PlayerCamera::GetSingleton()) cam->worldFOV = S.fov;
        R.camPos = pos; R.hasPose = true;
    }

    std::vector<RE::Actor*> IncludedActors()
    {
        std::vector<RE::Actor*> out;
        std::lock_guard l(g_lock);
        for (auto& e : g_actors)
            if (e.included)
                if (auto a = e.handle.get(); a && a->Is3DLoaded() && !a->IsDead()) out.push_back(a.get());
        return out;
    }

    bool ChooseShot()
    {
        auto actors = IncludedActors();
        if (actors.empty() || WeightedBody() < 0) return false;
        std::shuffle(actors.begin(), actors.end(), rng);
        for (auto* a : actors) {
            for (int tries = 0; tries < 6; ++tries) {
                const int body = WeightedBody();
                int shot = std::uniform_int_distribution<int>(0, ShotCount - 1)(rng);
                if (shot == Orbit && (!S.orbitEnabled || S.orbitSpeed <= 0)) shot = Medium;
                if (shot == R.shot) shot = (shot + 1) % ShotCount;
                const float dist = Rand(S.minDist, std::max(S.minDist, S.maxDist));
                for (int attempt = 0; attempt < 12; ++attempt) {
                    const float yaw = Rand(-65.f, 65.f) + (attempt % 4) * 90.f;
                    const float elev = (shot == High || shot == Low ? 0.f : Rand(-S.verticalVariation, S.verticalVariation) * 0.5f);
                    RE::NiPoint3 focus, pos;
                    Pose(a, body, shot, yaw, elev, dist, focus, pos);
                    if (!ClearPosition(focus, pos)) continue;
                    R.subject = a->CreateRefHandle();
                    R.body = body; R.shot = shot; R.yaw = yaw; R.elevation = elev; R.distScale = dist;
                    R.orbitDir = Rand(0, 1) < 0.5f ? -1.f : 1.f;
                    R.timeLeft = Rand(S.minDuration, std::max(S.minDuration, S.maxDuration));
                    R.focus = focus;
                    ApplyPose(pos, focus, 0.f, true);
                    SetStatus(std::string(ShotNames[shot]) + " - " + a->GetDisplayFullName() + " - " + Bodies[body].label);
                    return true;
                }
            }
        }
        return false;
    }

    void RefreshActors()
    {
        std::vector<ActorEntry> fresh;
        auto* player = RE::PlayerCharacter::GetSingleton();
        std::vector<RE::ActorHandle> handles;
        if (player) handles.push_back(player->GetHandle());
        if (auto* pl = RE::ProcessLists::GetSingleton())
            for (auto& h : pl->highActorHandles) if (h) handles.push_back(h);
        std::lock_guard l(g_lock);
        for (auto& h : handles) {
            auto a = h.get();
            if (!a || !a->Is3DLoaded()) continue;
            ActorEntry e; e.handle = h; e.name = a->GetDisplayFullName();
            for (auto& old : g_actors) if (old.handle == h) e.included = old.included;
            fresh.push_back(std::move(e));
        }
        g_actors = std::move(fresh);
    }

    void Start()
    {
        auto* cam = RE::PlayerCamera::GetSingleton();
        if (!cam) return;
        if (IncludedActors().empty()) { SetStatus("Include at least one actor first."); return; }
        R = Runtime{};
        R.wasFreeBefore = cam->IsInFreeCameraMode();
        if (!R.wasFreeBefore) cam->ToggleFreeCameraMode(false);   // false = don't freeze time
        g_running = true;
        g_last = Clock::now();
        if (!ChooseShot()) SetStatus("No clear shot yet. Retrying...");
    }

    void Stop()
    {
        auto* cam = RE::PlayerCamera::GetSingleton();
        g_running = false;
        if (cam && cam->IsInFreeCameraMode() && !R.wasFreeBefore) cam->ToggleFreeCameraMode(false);
        SetStatus("Stopped. Camera restored.");
    }

    void Tick()   // main thread, once per frame
    {
        if (g_refreshReq.exchange(false)) RefreshActors();
        if (g_startReq.exchange(false) && !g_running) Start();
        if (g_stopReq.exchange(false) && g_running) Stop();
        if (!g_running) return;

        const auto now = Clock::now();
        const float dt = std::min(std::chrono::duration<float>(now - g_last).count(), 0.1f);
        g_last = now;

        auto* ui = RE::UI::GetSingleton();
        if (ui && (ui->IsMenuOpen(RE::InventoryMenu::MENU_NAME) || ui->IsMenuOpen(RE::MapMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME))) return;   // pause behaviour

        R.noise += dt;
        R.timeLeft -= dt;
        auto a = R.subject.get();
        const bool usable = a && a->Is3DLoaded() && !a->IsDead();
        if (g_nextReq.exchange(false) || !usable || (S.autoCuts && R.timeLeft <= 0.f)) {
            if (!ChooseShot()) { R.timeLeft = 1.f; SetStatus("No clear shot. Holding camera; retrying shortly."); }
            return;
        }
        if (R.shot == Orbit && S.orbitEnabled) R.yaw = std::fmod(R.yaw + S.orbitSpeed * R.orbitDir * dt + 360.f, 360.f);

        RE::NiPoint3 focus, desired;
        Pose(a.get(), R.body, R.shot, R.yaw, R.elevation, R.distScale, focus, desired);
        const float blend = 1.f - std::exp(-S.tracking * dt);
        R.focus = { R.focus.x + (focus.x-R.focus.x)*blend, R.focus.y + (focus.y-R.focus.y)*blend, R.focus.z + (focus.z-R.focus.z)*blend };
        RE::NiPoint3 safe = desired;
        if (!ClearPosition(focus, safe)) { ApplyPose(R.camPos, R.focus, dt, false); return; }   // hold until next cut
        RE::NiPoint3 next{ R.camPos.x + (safe.x-R.camPos.x)*blend, R.camPos.y + (safe.y-R.camPos.y)*blend, R.camPos.z + (safe.z-R.camPos.z)*blend };
        ApplyPose(next, R.focus, dt, false);
    }

    // Hook Main::Update (SE 35565 / AE 36564) to run Tick once per frame.
    struct MainUpdateHook {
        static void Thunk() { func(); Tick(); }
        static inline REL::Relocation<decltype(Thunk)> func;
        static void Install()
        {
            REL::Relocation<std::uintptr_t> target{ REL::RelocationID(35565, 36564), REL::VariantOffset(0x748, 0xC26, 0x7EE) };
            SKSE::AllocTrampoline(14);
            auto& tramp = SKSE::GetTrampoline();
            func = tramp.write_call<5>(target.address(), Thunk);
        }
    };
}

// -------------------------------------------------------------------- menu
namespace Menu
{
    using namespace ImGuiMCP;
    using namespace Director;

    void __stdcall Render()
    {
        TextWrapped("%s", [] { std::lock_guard l(g_lock); return g_status; }().c_str());
        Separator();
        if (!g_running) { if (Button("Start Director")) g_startReq = true; }
        else            { if (Button("Stop and restore camera")) g_stopReq = true; }
        SameLine();
        if (Button("Next shot")) g_nextReq = true;

        SeparatorText("Focus actors");
        if (Button("Refresh nearby actors")) g_refreshReq = true;
        {
            std::lock_guard l(g_lock);
            int id = 0;
            for (auto& e : g_actors) {
                PushID(id++);
                Checkbox(e.name.c_str(), &e.included);
                PopID();
            }
        }

        SeparatorText("Shots");
        Checkbox("Automatic cuts", &S.autoCuts);
        Checkbox("Enable orbit shots", &S.orbitEnabled);
        SliderFloat("Shortest shot (s)", &S.minDuration, 1.f, 20.f);
        SliderFloat("Longest shot (s)", &S.maxDuration, 1.f, 30.f);
        SliderFloat("Min distance scale", &S.minDist, 0.5f, 2.5f);
        SliderFloat("Max distance scale", &S.maxDist, 0.5f, 2.5f);
        SliderFloat("Orbit speed (deg/s)", &S.orbitSpeed, 0.f, 30.f);
        SliderFloat("Vertical variation (deg)", &S.verticalVariation, 0.f, 60.f);

        SeparatorText("Movement");
        SliderFloat("Tracking response", &S.tracking, 1.f, 20.f);
        Checkbox("Subtle shake", &S.shake);
        SliderFloat("Shake (deg)", &S.shakeDeg, 0.f, 3.f);
        Checkbox("Avoid obstacles", &S.avoidObstacles);
        SliderFloat("Clearance (units)", &S.clearance, 4.f, 40.f);
        SliderFloat("Front correction (deg)", &S.frontCorrection, -180.f, 180.f);
        SliderFloat("Field of view (0 = untouched)", &S.fov, 0.f, 120.f);

        SeparatorText("Body targets and priority");
        for (int i = 0; i < BodyCount; ++i) {
            PushID(i);
            Checkbox(Bodies[i].label, &Bodies[i].enabled);
            SameLine();
            SliderFloat("##prio", &Bodies[i].priority, 1.f, 10.f);
            PopID();
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* m) {
        if (m->type == SKSE::MessagingInterface::kDataLoaded) {
            if (SKSEMenuFramework::IsInstalled()) {
                SKSEMenuFramework::SetSection("Camera Director");
                SKSEMenuFramework::AddSectionItem("Director", Menu::Render);
            } else {
                SKSE::log::warn("SKSE Menu Framework not installed; no menu will be shown.");
            }
        }
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame)
            Director::g_running = false;
    });
    Director::MainUpdateHook::Install();
    return true;
}
