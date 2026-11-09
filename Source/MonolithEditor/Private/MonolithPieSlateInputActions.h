#pragma once

#include "CoreMinimal.h"
#include "MonolithToolRegistry.h"

class FJsonObject;

// Slate-layer Play-In-Editor input injection (editor namespace).
//
// Ported from UnrealClaude's pie_input tool (BanMing fork). These actions drive
// UMG/CommonUI the way a real user does — through FSlateApplication — which is
// the only path that reaches widget focus and pointer handlers:
//
//   pie_slate_input{action:"mouse"}           — synthetic mouse down/up/click/move at screen coords.
//   pie_slate_input{action:"click_widget"}    — resolve a UUserWidget instance (or child) and click its centre.
//   pie_slate_input{action:"gamepad_button"}  — controller button via FSlateApplication::OnControllerButtonPressed.
//   pie_slate_input{action:"gamepad_axis"}    — controller analog axis via OnControllerAnalog.
//   pie_slate_input{action:"get_focus"}       — read back the widget that currently holds Slate focus.
//
// PlayerInput-level injection (what editor.pie_inject_input_action does) never
// reaches UMG: the widget tree consumes input through Slate, so UMG-driving
// automation has to go through this entry point. All game-thread-only.
class FMonolithPieSlateInputActions
{
public:
	static void RegisterActions(FMonolithToolRegistry& Registry);

	static FMonolithActionResult HandleInjectInput(const TSharedPtr<FJsonObject>& Params);
};