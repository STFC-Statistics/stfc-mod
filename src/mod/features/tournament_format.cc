// Tournament progress formatting: [ui] tournament_progress_use_locale, tournament_progress_decimals and
// tournament_progress_abbreviate control how tournament and Alliance Games progress numbers render —
// thousands separators, culture-specific grouping, decimal truncation and abbreviation.

#include "config.h"
#include "features/features.h"

#include "game/tournaments.h"
#include "game/ui.h"

#include <il2cpp/hook.h>
#include <il2cpp/il2cpp.h>
#include <spdlog/spdlog.h>

#include <unordered_set>

namespace
{
thread_local int tournament_progress_binding_depth = 0;

// Localizers that render tournament score/progress values. Once a localizer is registered, its formatting
// flags are (re)applied on every parameter bind, so reactive updates stay formatted even when they run
// outside an initialise call.
std::unordered_set<TextLocalizer*> tournament_format_localizers;

struct TournamentProgressBindingScope {
  TournamentProgressBindingScope() { ++tournament_progress_binding_depth; }
  ~TournamentProgressBindingScope() { --tournament_progress_binding_depth; }
};

void EnableLocalizerNumberFormatting(TextLocalizer* localizer)
{
  if (!localizer)
    return;
  const auto& ui = Config::Get().ui;
  localizer->SetForceLocalizeParams(true);
  localizer->SetForceCommas(true);
  localizer->SetUseCultureVariant(ui.tournament_progress_use_locale);
  localizer->SetAbbreviateNumbers(ui.tournament_progress_abbreviate);
  if (ui.tournament_progress_decimals >= 0) {
    localizer->SetTruncateDecimals(true);
    localizer->SetSignificantDecimals(ui.tournament_progress_decimals);
  }
}

void ApplyContextNumberFormatting(LocaleTextContext* context)
{
  if (!context)
    return;
  const auto& ui = Config::Get().ui;
  context->SetOverrideNumberSettings(true);
  context->SetUseCultureVariant(ui.tournament_progress_use_locale);
  context->SetForceLocalizeParams(true);
  context->EnableForceCommasOverride(true, true);
  context->SetAbbreviateNumbers(ui.tournament_progress_abbreviate);
  if (ui.tournament_progress_decimals >= 0) {
    context->SetTruncateDecimals(true);
    context->SetSignificantDecimals(ui.tournament_progress_decimals);
  }
}

void TrackLocalizer(TextLocalizer* localizer)
{
  if (!localizer)
    return;
  EnableLocalizerNumberFormatting(localizer);
  tournament_format_localizers.insert(localizer);
}

void TrackProgressBarDynamicValue(SimpleProgressBarWidget* bar)
{
  if (bar)
    TrackLocalizer(bar->CurrentDynamicValue());
}

void TrackSectionLocalizers(TournamentDetailSectionViewController* controller)
{
  TrackProgressBarDynamicValue(controller->ProgressBar());
  TrackProgressBarDynamicValue(controller->FaceOffProgressBar());
  TrackLocalizer(controller->ScoreNextRewardText());
}

void TrackTaskDetailsProgressBar(TaskDetailsWidget* widget)
{
  auto* bar = widget->ProgressBarWidget();
  if (!bar)
    return;
  if (auto* simple = bar->As<SimpleProgressBarWidget>()) {
    TrackLocalizer(simple->CurrentDynamicValue());
    return;
  }
  if (auto* legacy = bar->As<LegacyProgressBar>()) {
    TrackLocalizer(legacy->CurrentDynamicValue());
    TrackLocalizer(legacy->CurrentValue());
    TrackLocalizer(legacy->CurrentValueXofY());
    TrackLocalizer(legacy->CompoundValue());
    TrackLocalizer(legacy->PercentValue());
    TrackLocalizer(legacy->MinValue());
    TrackLocalizer(legacy->MaxValue());
  }
}

void FormatContextArgs(il2cpp::Array<Il2CppObject*>* args)
{
  if (!args)
    return;
  for (auto* arg : *args)
    if (auto* context = static_cast<il2cpp::Object*>(arg)->As<LocaleTextContext>())
      ApplyContextNumberFormatting(context);
}

bool ShouldFormatTournamentProgress(TextLocalizer* localizer)
{ return tournament_progress_binding_depth > 0 || tournament_format_localizers.contains(localizer); }

void TournamentDetailSectionViewController_InitialiseFromContext_Hook(auto original,
                                                                      TournamentDetailSectionViewController* _this)
{
  TournamentProgressBindingScope scope;
  TrackSectionLocalizers(_this);
  original(_this);
}

void TournamentDetailSectionViewController_InitialiseDetailPanel_Hook(auto original,
                                                                      TournamentDetailSectionViewController* _this,
                                                                      il2cpp::Object* tournament)
{
  TournamentProgressBindingScope scope;
  TrackSectionLocalizers(_this);
  original(_this, tournament);
}

void TournamentDetailSectionViewController_InitialiseProgressBar_Hook(auto original,
                                                                      TournamentDetailSectionViewController* _this)
{
  TournamentProgressBindingScope scope;
  TrackSectionLocalizers(_this);
  original(_this);
}

void TournamentDetailSectionViewController_InitialiseNextMilestoneReward_Hook(
    auto original, TournamentDetailSectionViewController* _this)
{
  TournamentProgressBindingScope scope;
  TrackSectionLocalizers(_this);
  original(_this);
}

void TournamentDetailProgressWidget_InitialiseProgressBar_Hook(auto original, TournamentDetailProgressWidget* _this)
{
  TournamentProgressBindingScope scope;
  TrackProgressBarDynamicValue(_this->ProgressBar());
  original(_this);
}

void TournamentDetailProgressWidget_SetWidgetData_Hook(auto original, TournamentDetailProgressWidget* _this)
{
  TournamentProgressBindingScope scope;
  TrackLocalizer(_this->Score());
  TrackLocalizer(_this->HeroicScore());
  TrackProgressBarDynamicValue(_this->ProgressBar());
  original(_this);
}

void TaskDetailsWidget_SetWidgetData_Hook(auto original, TaskDetailsWidget* _this)
{
  TournamentProgressBindingScope scope;
  TrackTaskDetailsProgressBar(_this);
  original(_this);
}

void TaskDetailsWidget_SetProgressBarData_Hook(auto original, TaskDetailsWidget* _this)
{
  TournamentProgressBindingScope scope;
  TrackTaskDetailsProgressBar(_this);
  original(_this);
}

void TournamentProgress_TextLocalizer_SetContext_Hook(auto original, TextLocalizer* _this, LocaleTextContext* context)
{
  if (ShouldFormatTournamentProgress(_this)) {
    ApplyContextNumberFormatting(context);
    TrackLocalizer(_this);
  }
  original(_this, context);
}

void TournamentProgress_TextLocalizer_SetLocalTextParameters_Hook(auto original, TextLocalizer* _this, bool parse_id,
                                                                  il2cpp::Array<Il2CppObject*>* args)
{
  if (ShouldFormatTournamentProgress(_this)) {
    EnableLocalizerNumberFormatting(_this);
    FormatContextArgs(args);
  }
  original(_this, parse_id, args);
}

bool InstallTournamentProgressFormat()
{
  il2cpp::HookSet hooks("TournamentProgressFormat");
  IL2CPP_STAGE(hooks, TextLocalizer::Class::Method("SetContext", 1), TournamentProgress_TextLocalizer_SetContext_Hook);
  IL2CPP_STAGE(hooks, TextLocalizer::Class::Method("SetLocalTextParameters", 2),
               TournamentProgress_TextLocalizer_SetLocalTextParameters_Hook);
  IL2CPP_STAGE(hooks, TournamentDetailSectionViewController::Class::Method("InitialiseFromContext", 0),
               TournamentDetailSectionViewController_InitialiseFromContext_Hook);
  IL2CPP_STAGE(hooks, TournamentDetailSectionViewController::Class::Method("InitialiseDetailPanel", 1),
               TournamentDetailSectionViewController_InitialiseDetailPanel_Hook);
  IL2CPP_STAGE(hooks, TournamentDetailSectionViewController::Class::Method("InitialiseProgressBar", 0),
               TournamentDetailSectionViewController_InitialiseProgressBar_Hook);
  IL2CPP_STAGE(hooks, TournamentDetailSectionViewController::Class::Method("InitialiseNextMilestoneReward", 0),
               TournamentDetailSectionViewController_InitialiseNextMilestoneReward_Hook);
  IL2CPP_STAGE(hooks, TournamentDetailProgressWidget::Class::Method("InitialiseProgressBar", 0),
               TournamentDetailProgressWidget_InitialiseProgressBar_Hook);
  IL2CPP_STAGE(hooks, TournamentDetailProgressWidget::Class::Method("SetWidgetData", 0),
               TournamentDetailProgressWidget_SetWidgetData_Hook);
  IL2CPP_STAGE(hooks, TaskDetailsWidget::Class::Method("SetWidgetData", 0), TaskDetailsWidget_SetWidgetData_Hook);
  IL2CPP_STAGE(hooks, TaskDetailsWidget::Class::Method("SetProgressBarData", 0),
               TaskDetailsWidget_SetProgressBarData_Hook);
  return hooks.Commit();
}
} // namespace

const Feature kTournamentProgressFormat{"TournamentProgressFormat", &Config::Patches::tournamentprogressformathooks,
                                        InstallTournamentProgressFormat};
