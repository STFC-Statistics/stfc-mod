#include <il2cpp/il2cpp_helper.h>
#include <il2cpp/method_contract.h>

#include "hook_health.h"
#include "prime/AllianceStarbaseObjectViewerWidget.h"
#include "prime/AnimatedRewardsScreenViewController.h"
#include "prime/ArmadaObjectViewerWidget.h"
#include "prime/ArtifactHallDetailsViewController.h"
#include "prime/AssignShipsWidget.h"
#include "prime/CelestialObjectViewerWidget.h"
#include "prime/EmbassyObjectViewer.h"
#include "prime/FleetBarViewController.h"
#include "prime/FleetMeshSelector.h"
#include "prime/FullScreenChatViewController.h"
#include "prime/HousingObjectViewerWidget.h"
#include "prime/InventoryListViewController.h"
#include "prime/MiningObjectViewerWidget.h"
#include "prime/OfficerAssignmentViewController.h"
#include "prime/MissionsObjectViewerWidget.h"
#include "prime/NavigationInteractionUIViewController.h"
#include "prime/PreScanTargetWidget.h"
#include "prime/ElementSelectorViewController.h"
#include "prime/ShipManagementViewController.h"
#include "prime/ShipManagementScreenStateViewController.h"
#include "prime/StarNodeObjectViewerWidget.h"

#include <EASTL/unordered_map.h>
#include <EASTL/unordered_set.h>
#include <EASTL/vector.h>
#include <spdlog/spdlog.h>
#include <spud/detour.h>

#include <typeinfo>

eastl::unordered_map<Il2CppClass*, eastl::vector<uintptr_t>> tracked_objects;

void add_to_tracking_recursive(Il2CppClass* klass, void* _this)
{
  if (!klass) {
    return;
  }

  auto& tracked_object_vector = tracked_objects[klass];
  tracked_object_vector.emplace_back(uintptr_t(_this));

  return add_to_tracking_recursive(klass->parent, _this);
}

void remove_from_tracking_all(void* _this)
{
#define GET_CLASS(obj) ((Il2CppClass*)(((size_t)obj) & ~(size_t)1))
  for (auto& [klass, tracked_object_vector] : tracked_objects) {
    tracked_object_vector.erase_first(uintptr_t(_this));
  }
#undef GET_CLASS
}

void* track_ctor(auto original, void* _this)
{
  auto obj = original(_this);
  if (_this == nullptr) {
    return _this;
  }

  auto cls = (Il2CppObject*)_this;
  if (cls->klass == nullptr) {
    return obj;
  }

  spdlog::trace("Tracking {}({})", _this, cls->klass->name);
  add_to_tracking_recursive(cls->klass, _this);
  return obj;
}

void track_destroy(auto original, Il2CppObject* _this, uint64_t a2, uint64_t a3)
{
#define GET_CLASS(obj) ((Il2CppClass*)(((size_t)obj) & ~(size_t)1))
  if (_this != nullptr) {
    if (_this->klass != nullptr) {
      spdlog::trace("Clearing {}({})", (void*)_this, GET_CLASS(_this->klass)->name);
    }
    remove_from_tracking_all(_this);
  }
  return original(_this, a2, a3);
#undef GET_CLASS
}

void track_free(auto original, void* _this)
{
  if (_this != nullptr) {
    remove_from_tracking_all(_this);
  }
  return original(_this);
}

void artifact_details_bind_hook(auto original, Il2CppObject* _this)
{
  original(_this);
  if (!_this || !_this->klass)
    return;

  remove_from_tracking_all(_this);
  add_to_tracking_recursive(_this->klass, _this);
}

void artifact_details_release_hook(auto original, Il2CppObject* _this)
{
  if (_this) {
    remove_from_tracking_all(_this);
  }
  original(_this);
}

void artifact_details_bind_hook(auto original, Il2CppObject* _this)
{
  original(_this);
  if (!_this || !_this->klass)
    return;

  std::scoped_lock lk{tracked_objects_mutex};
  remove_from_tracking_all(_this);
  add_to_tracking_recursive(_this->klass, _this);
}

void artifact_details_release_hook(auto original, Il2CppObject* _this)
{
  if (_this) {
    std::scoped_lock lk{tracked_objects_mutex};
    remove_from_tracking_all(_this);
  }
  original(_this);
}

void calc_liveness_hook(auto original, void* state)
{
  original(state);

  eastl::vector<eastl::pair<Il2CppClass*, uintptr_t>> objects_to_free;
  eastl::unordered_set<uintptr_t>                     objects_seen;
#define IS_MARKED(obj) (((size_t)(obj)->klass) & (size_t)1)
  for (auto& [klass, objects] : tracked_objects) {
    for (auto object : objects) {
      if (IS_MARKED((Il2CppObject*)object) && objects_seen.find(object) == objects_seen.end()) {
        objects_to_free.emplace_back(klass, object);
        objects_seen.emplace(object);
      }
    }
  }

#undef IS_MARKED

#define GET_CLASS(obj) ((Il2CppClass*)(((size_t)obj) & ~(size_t)1))
  for (auto& [klass, object] : objects_to_free) {
    spdlog::trace("Clearing {}({})", (void*)object, GET_CLASS(klass)->name);
    remove_from_tracking_all((void*)object);
  }
#undef GET_CLASS
}

static eastl::unordered_set<void*> seen_ctor;
static eastl::unordered_set<void*> seen_destroy;

template <typename T> void TrackObject()
{
  auto& object_class = T::get_class_helper();
  if (!object_class.isValidHelper()) {
    HookHealth::MarkPartial("object tracker class not found");
    spdlog::warn("TrackObject<{}>: class not found, skipping", typeid(T).name());
    return;
  }
  auto  ctor         = object_class.GetMethod(".ctor");
  auto  on_destroy   = object_class.GetMethod("OnDestroy");
  if (!ctor || !on_destroy) {
    HookHealth::MarkPartial("object tracker method not found");
    spdlog::warn("TrackObject<{}>: .ctor or OnDestroy not found (ctor={} onDestroy={}), skipping",
                 typeid(T).name(), (void*)ctor, (void*)on_destroy);
    return;
  }
  if (seen_ctor.find(ctor) == seen_ctor.end()) {
    SPUD_STATIC_DETOUR(ctor, track_ctor);
    seen_ctor.emplace(ctor);
  }

  if (seen_destroy.find(on_destroy) == seen_destroy.end()) {
    SPUD_STATIC_DETOUR(on_destroy, track_destroy);
    seen_destroy.emplace(on_destroy);
  }
}

void TrackArtifactDetailsCanvas()
{
  auto* cls = ArtifactHallDetailsViewController::get_class_helper().get_cls();
  const auto* bind = method_contract::Resolve(cls, "OnDidBindCanvasContext", false, "System.Void", {});
  const auto* release = method_contract::Resolve(cls, "OnAboutToReleaseCanvasContext", false, "System.Void", {});
  if (!bind || !release || bind->has_full_generic_sharing_signature || release->has_full_generic_sharing_signature) {
    spdlog::warn("Object tracker: artifact details canvas lifecycle unavailable; artifact arrow navigation disabled");
    return;
  }

  const bool bind_installed = SPUD_STATIC_DETOUR(bind->methodPointer, artifact_details_bind_hook);
  const bool release_installed = SPUD_STATIC_DETOUR(release->methodPointer, artifact_details_release_hook);
  if (bind_installed && release_installed)
    spdlog::info("Object tracker: tracking artifact details through canvas lifecycle");
  else
    spdlog::warn("Object tracker: artifact details canvas hooks were not installed; artifact arrow navigation disabled");
}

void InstallObjectTrackers()
{
  TrackObject<PreScanTargetWidget>();
  TrackObject<FleetBarViewController>();
  TrackObject<FleetMeshSelector>();
  TrackObject<AllianceStarbaseObjectViewerWidget>();
  TrackObject<AnimatedRewardsScreenViewController>();
  TrackObject<ArmadaObjectViewerWidget>();
  TrackArtifactDetailsCanvas();
  TrackObject<AssignShipsWidget>();
  TrackObject<CelestialObjectViewerWidget>();
  TrackObject<EmbassyObjectViewer>();
  TrackObject<FullScreenChatViewController>();
  TrackObject<HousingObjectViewerWidget>();
  TrackObject<InventoryListViewController>();
  TrackObject<MiningObjectViewerWidget>();
  TrackObject<MissionsObjectViewerWidget>();
  TrackObject<NavigationInteractionUIViewController>();
  TrackObject<OfficerAssignmentViewController>();
  TrackObject<ElementSelectorViewController>();
  TrackObject<ShipManagementViewController>();
  TrackObject<ShipManagementScreenStateViewController>();
  TrackObject<StarNodeObjectViewerWidget>();

  if (il2cpp_unity_liveness_finalize == nullptr) {
    HookHealth::MarkPartial("IL2CPP liveness finalizer unavailable");
    spdlog::warn("Unable to resolve il2cpp_unity_liveness_finalize; object cleanup disabled");
    return;
  }
  SPUD_STATIC_DETOUR(il2cpp_unity_liveness_finalize, calc_liveness_hook);

}
