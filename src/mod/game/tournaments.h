#pragma once

// Tournament (Alliance Games) detail UI: the section controller and progress widget that render tournament
// scores, and the task details widget whose bar shows task progress.

#include "ui.h"

#include <il2cpp/il2cpp.h>

struct TournamentDetailSectionViewController : il2cpp::Object {
  using Class = il2cpp::Class<"Assembly-CSharp", "Digit.Prime.Tournaments", "TournamentDetailSectionViewController">;

  TextLocalizer* ScoreNextRewardText()
  { return Field<"_scoreNextRewardText", TextLocalizer*>(); }
  SimpleProgressBarWidget* ProgressBar()
  { return Field<"_progressBar", SimpleProgressBarWidget*>(); }
  SimpleProgressBarWidget* FaceOffProgressBar()
  { return Field<"_faceOffProgressBar", SimpleProgressBarWidget*>(); }
};

struct TournamentDetailProgressWidget : il2cpp::Object {
  using Class = il2cpp::Class<"Assembly-CSharp", "Digit.Prime.Tournaments", "TournamentDetailProgressWidget">;

  TextLocalizer* Score()
  { return Field<"_score", TextLocalizer*>(); }
  TextLocalizer* HeroicScore()
  { return Field<"_heroicScore", TextLocalizer*>(); }
  SimpleProgressBarWidget* ProgressBar()
  { return Field<"_progressBar", SimpleProgressBarWidget*>(); }
};

// Alliance Games task details bind their progress to _progressBarWidget. The prefab holds a
// SimpleProgressBarWidget today; other prefabs can hold a LegacyProgressBar.
struct TaskDetailsWidget : il2cpp::Object {
  using Class = il2cpp::Class<"Assembly-CSharp", "Digit.Prime.Alliances.Games", "TaskDetailsWidget">;

  il2cpp::Object* ProgressBarWidget()
  { return Field<"_progressBarWidget", il2cpp::Object*>(); }
};
