// MonolithPieSlateInputActions.cpp
//
// Slate-layer input injection for Play-In-Editor sessions.
//
// Ported from UnrealClaude's pie_input tool (BanMing fork), which the project
// depends on for UI-driven regression automation:
//   - mouse / click_widget : drive UMG widgets by dispatching real Slate
//     pointer events, so UUserWidget::NativeOnMouseButtonDown actually fires.
//     PlayerInput-level key injection cannot reach UMG — that is the whole
//     reason this path exists.
//   - gamepad_button / gamepad_axis : drive the CommonUI focus path the way a
//     physical pad does, which is what ADR-0036's gamepad step automation
//     needs.
//   - get_focus : read back which widget currently holds Slate focus, the
//     observable half of that same assertion loop.
//
// Actions that already have a Monolith equivalent are deliberately NOT ported:
//   key / action / axis      -> editor.run_console_command, editor.pie_inject_input_action
//   inject_action            -> editor.pie_inject_input_action
//   move_to / look_at        -> editor.pie_set_control_rotation (camera), or python

#include "MonolithPieSlateInputActions.h"
#include "MonolithJsonUtils.h"
#include "MonolithParamSchema.h"

#include "Editor.h"
#include "Engine/World.h"
#include "Engine/GameViewportClient.h"
#include "Framework/Application/SlateApplication.h"
#include "GenericPlatform/GenericApplicationMessageHandler.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "GenericPlatform/GenericWindow.h"
#include "InputCoreTypes.h"
#include "Layout/Geometry.h"
#include "Types/ReflectionMetadata.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWidget.h"

#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetBlueprintLibrary.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"

namespace MonolithPieSlateInput
{
	/**
	 * Return the active PIE world, or null when no PIE session is running.
	 *
	 * @return First EWorldType::PIE world owned by GEditor, or null.
	 */
	static UWorld* GetPIEWorld()
	{
		if (!GEditor)
		{
			return nullptr;
		}

		for (const FWorldContext& Context : GEditor->GetWorldContexts())
		{
			if (Context.WorldType == EWorldType::PIE && Context.World())
			{
				return Context.World();
			}
		}

		return nullptr;
	}

	/**
	 * Platform user that injected input is attributed to.
	 *
	 * Never hardcode index 0: UE 5.8 models platform users and input devices as
	 * distinct strong types, and the mapper is the supported way to go from one
	 * to the other. On desktop both resolve to static ids, so this works with no
	 * physical controller attached.
	 */
	static FPlatformUserId GetInjectionPlatformUser()
	{
		return IPlatformInputDeviceMapper::Get().GetPrimaryPlatformUser();
	}

	/** @return Default input device for the primary platform user (see above). */
	static FInputDeviceId GetInjectionInputDevice()
	{
		return IPlatformInputDeviceMapper::Get().GetDefaultInputDevice();
	}

	/**
	 * Slate user index for focus queries, derived from the primary platform user.
	 *
	 * @return Non-negative user index; clamps to 0 when the mapper reports an
	 *         invalid id, so GetUserFocusedWidget never receives a wrapped value.
	 */
	static int32 GetInjectionUserIndex()
	{
		const int32 Index = GetInjectionPlatformUser().GetInternalId();
		return Index >= 0 ? Index : 0;
	}

	/**
	 * Map a short mouse-button name to its FKey.
	 *
	 * @param ButtonName Caller-supplied name: Left/LMB, Right/RMB, Middle/MMB
	 *                   (case-insensitive).
	 * @param OutKey     Resolved key on success.
	 * @return true when the name was recognised.
	 */
	static bool ResolveMouseButtonKey(const FString& ButtonName, FKey& OutKey)
	{
		if (ButtonName.Equals(TEXT("Left"), ESearchCase::IgnoreCase) ||
			ButtonName.Equals(TEXT("LMB"), ESearchCase::IgnoreCase))
		{
			OutKey = EKeys::LeftMouseButton;
			return true;
		}
		if (ButtonName.Equals(TEXT("Right"), ESearchCase::IgnoreCase) ||
			ButtonName.Equals(TEXT("RMB"), ESearchCase::IgnoreCase))
		{
			OutKey = EKeys::RightMouseButton;
			return true;
		}
		if (ButtonName.Equals(TEXT("Middle"), ESearchCase::IgnoreCase) ||
			ButtonName.Equals(TEXT("MMB"), ESearchCase::IgnoreCase))
		{
			OutKey = EKeys::MiddleMouseButton;
			return true;
		}
		return false;
	}

	/**
	 * Resolve a caller-supplied gamepad key name to a validated FName.
	 *
	 * Accepts the bare FGamepadKeyNames member name ("FaceButtonBottom") or the
	 * underlying FKey name ("Gamepad_FaceButton_Bottom").
	 *
	 * Validation before injection is mandatory: FSlateApplication's controller
	 * entry points run ensureMsgf on key validity, so an unknown name would
	 * produce an engine ensure instead of a clean error.
	 *
	 * @param InName   Caller-supplied name, either form.
	 * @param OutName  Resolved key FName on success.
	 * @param OutError Set on failure; lists the accepted short names.
	 * @return true on success.
	 */
	static bool ResolveGamepadKeyName(const FString& InName, FName& OutName, FString& OutError)
	{
		// Keep this table aligned with FGamepadKeyNames in
		// GenericApplicationMessageHandler.h.
		static const TMap<FString, FName> ShortNameMap = {
			{ TEXT("LeftAnalogX"),          FGamepadKeyNames::LeftAnalogX },
			{ TEXT("LeftAnalogY"),          FGamepadKeyNames::LeftAnalogY },
			{ TEXT("RightAnalogX"),         FGamepadKeyNames::RightAnalogX },
			{ TEXT("RightAnalogY"),         FGamepadKeyNames::RightAnalogY },
			{ TEXT("LeftTriggerAnalog"),    FGamepadKeyNames::LeftTriggerAnalog },
			{ TEXT("RightTriggerAnalog"),   FGamepadKeyNames::RightTriggerAnalog },
			{ TEXT("LeftThumb"),            FGamepadKeyNames::LeftThumb },
			{ TEXT("RightThumb"),           FGamepadKeyNames::RightThumb },
			{ TEXT("SpecialLeft"),          FGamepadKeyNames::SpecialLeft },
			{ TEXT("SpecialLeft_X"),        FGamepadKeyNames::SpecialLeft_X },
			{ TEXT("SpecialLeft_Y"),        FGamepadKeyNames::SpecialLeft_Y },
			{ TEXT("SpecialRight"),         FGamepadKeyNames::SpecialRight },
			{ TEXT("FaceButtonBottom"),     FGamepadKeyNames::FaceButtonBottom },
			{ TEXT("FaceButtonRight"),      FGamepadKeyNames::FaceButtonRight },
			{ TEXT("FaceButtonLeft"),       FGamepadKeyNames::FaceButtonLeft },
			{ TEXT("FaceButtonTop"),        FGamepadKeyNames::FaceButtonTop },
			{ TEXT("LeftShoulder"),         FGamepadKeyNames::LeftShoulder },
			{ TEXT("RightShoulder"),        FGamepadKeyNames::RightShoulder },
			{ TEXT("LeftTriggerThreshold"), FGamepadKeyNames::LeftTriggerThreshold },
			{ TEXT("RightTriggerThreshold"),FGamepadKeyNames::RightTriggerThreshold },
			{ TEXT("DPadUp"),               FGamepadKeyNames::DPadUp },
			{ TEXT("DPadDown"),             FGamepadKeyNames::DPadDown },
			{ TEXT("DPadRight"),            FGamepadKeyNames::DPadRight },
			{ TEXT("DPadLeft"),             FGamepadKeyNames::DPadLeft },
			{ TEXT("LeftStickUp"),          FGamepadKeyNames::LeftStickUp },
			{ TEXT("LeftStickDown"),        FGamepadKeyNames::LeftStickDown },
			{ TEXT("LeftStickRight"),       FGamepadKeyNames::LeftStickRight },
			{ TEXT("LeftStickLeft"),        FGamepadKeyNames::LeftStickLeft },
			{ TEXT("RightStickUp"),         FGamepadKeyNames::RightStickUp },
			{ TEXT("RightStickDown"),       FGamepadKeyNames::RightStickDown },
			{ TEXT("RightStickRight"),      FGamepadKeyNames::RightStickRight },
			{ TEXT("RightStickLeft"),       FGamepadKeyNames::RightStickLeft },
		};

		FName Resolved = NAME_None;
		for (const TPair<FString, FName>& Pair : ShortNameMap)
		{
			if (Pair.Key.Equals(InName, ESearchCase::IgnoreCase))
			{
				Resolved = Pair.Value;
				break;
			}
		}

		if (Resolved.IsNone())
		{
			Resolved = FName(*InName);
		}

		// Step 3 — validate against the FKey registry. This is what keeps the
		// engine ensure from firing on a typo.
		if (!FKey(Resolved).IsValid())
		{
			TArray<FString> ShortNames;
			ShortNameMap.GetKeys(ShortNames);
			ShortNames.Sort();
			OutError = FString::Printf(
				TEXT("Unknown gamepad key '%s'. Valid short names: %s. ")
				TEXT("Full FKey names (e.g. 'Gamepad_FaceButton_Bottom') are also accepted."),
				*InName, *FString::Join(ShortNames, TEXT(", ")));
			return false;
		}

		OutName = Resolved;
		return true;
	}

	/**
	 * Build a "Child < Parent < Grandparent" Slate type chain for a widget.
	 *
	 * @param Widget   Leaf widget to describe. Invalid yields an empty string.
	 * @param MaxDepth Recursion bound so a deep or cyclic tree cannot produce
	 *                 unbounded output.
	 * @return Slate type chain, deepest first.
	 */
	static FString DescribeWidgetPath(const TSharedPtr<SWidget>& Widget, int32 MaxDepth = 12)
	{
		FString Path;
		TSharedPtr<SWidget> Current = Widget;
		for (int32 Depth = 0; Current.IsValid() && Depth < MaxDepth; ++Depth)
		{
			if (!Path.IsEmpty())
			{
				Path += TEXT(" < ");
			}
			Path += Current->GetTypeAsString();
			Current = Current->GetParentWidget();
		}
		return Path;
	}

	/**
	 * Absolute screen-space origin of the PIE viewport widget.
	 *
	 * @param OutOffset Screen-space top-left of the SViewport hosting PIE.
	 * @param OutError  Set on failure, with a message that distinguishes
	 *                  "no PIE" from "layout has not run yet" so callers know
	 *                  whether to retry.
	 * @return true on success.
	 */
	static bool ResolveViewportAbsoluteOffset(FVector2D& OutOffset, FString& OutError)
	{
		UWorld* PIEWorld = GetPIEWorld();
		if (!PIEWorld)
		{
			OutError = TEXT("coord_space='viewport' requires an active PIE session");
			return false;
		}

		UGameViewportClient* ViewportClient = PIEWorld->GetGameViewport();
		if (!ViewportClient)
		{
			OutError = TEXT("PIE world has no GameViewportClient");
			return false;
		}

		TSharedPtr<SViewport> ViewportWidget = ViewportClient->GetGameViewportWidget();
		if (!ViewportWidget.IsValid())
		{
			OutError = TEXT("PIE viewport widget is not yet realized (try again after the first frame)");
			return false;
		}

		const FGeometry& Geo = ViewportWidget->GetCachedGeometry();
		if (FVector2D(Geo.GetAbsoluteSize()).IsNearlyZero())
		{
			OutError = TEXT("PIE viewport widget has zero cached geometry; layout pass has not yet run");
			return false;
		}

		OutOffset = FVector2D(Geo.GetAbsolutePosition());
		return true;
	}

	/**
	 * Dispatch a synthetic mouse event through FSlateApplication.
	 *
	 * Slate is the canonical UMG input router: PlayerInput-level key injection
	 * does not reach widgets, which is why this path uses the Slate APIs
	 * directly so UUserWidget::NativeOnMouseButtonDown fires.
	 *
	 * Steps:
	 *   1. Position the platform cursor (SetCursorPos) so downstream pointer
	 *      payloads agree on the same coordinates.
	 *   2. Synthesize a move first: skipping it can leave UMG holding stale
	 *      hover, and the button-down then lands on the previously hovered
	 *      widget.
	 *   3. Dispatch down and/or up per EventType.
	 *
	 * @param AbsX      Absolute screen X in DPI-scaled pixels.
	 * @param AbsY      Absolute screen Y in DPI-scaled pixels.
	 * @param Button    Mouse key to press/release.
	 * @param EventType click | down | up | move (case-insensitive).
	 * @param OutError  Set on failure.
	 * @return true on success.
	 */
	static bool FireSlateMouseEvent(double AbsX, double AbsY, const FKey& Button,
		const FString& EventType, FString& OutError)
	{
		if (!FSlateApplication::IsInitialized())
		{
			OutError = TEXT("FSlateApplication not initialized");
			return false;
		}
		FSlateApplication& Slate = FSlateApplication::Get();

		const FVector2D AbsPos(AbsX, AbsY);
		Slate.SetCursorPos(AbsPos);

		const bool bIsDown = EventType.Equals(TEXT("down"), ESearchCase::IgnoreCase) ||
			EventType.Equals(TEXT("click"), ESearchCase::IgnoreCase);
		const bool bIsUp = EventType.Equals(TEXT("up"), ESearchCase::IgnoreCase) ||
			EventType.Equals(TEXT("click"), ESearchCase::IgnoreCase);
		const bool bIsMove = EventType.Equals(TEXT("move"), ESearchCase::IgnoreCase);

		if (!bIsDown && !bIsUp && !bIsMove)
		{
			OutError = FString::Printf(TEXT("Unknown event '%s'. Valid: click, down, up, move"), *EventType);
			return false;
		}

		// An up-event carries the button as "effecting" but must NOT list it as
		// still-pressed; Slate uses that distinction to route the release.
		TSet<FKey> PressedForDown;
		if (Button.IsValid())
		{
			PressedForDown.Add(Button);
		}
		const TSet<FKey> PressedForUpOrMove;

		const FModifierKeysState Modifiers;
		const uint32 PointerIndex = 0;

		{
			FPointerEvent MoveEvent(
				PointerIndex,
				AbsPos,
				AbsPos,
				PressedForUpOrMove,
				FKey(),       // no effecting button on a hover-refresh
				0.0f,         // wheel delta
				Modifiers
			);
			Slate.ProcessMouseMoveEvent(MoveEvent, /*bIsSynthetic=*/false);
		}

		// An empty platform-window pointer lets Slate resolve the topmost
		// relevant window itself.
		const TSharedPtr<FGenericWindow> NullPlatformWindow;

		if (bIsMove)
		{
			// Hover refresh above is the whole event.
		}
		else if (EventType.Equals(TEXT("down"), ESearchCase::IgnoreCase))
		{
			FPointerEvent DownEvent(PointerIndex, AbsPos, AbsPos, PressedForDown,
				Button, 0.0f, Modifiers);
			Slate.ProcessMouseButtonDownEvent(NullPlatformWindow, DownEvent);
		}
		else if (EventType.Equals(TEXT("up"), ESearchCase::IgnoreCase))
		{
			FPointerEvent UpEvent(PointerIndex, AbsPos, AbsPos, PressedForUpOrMove,
				Button, 0.0f, Modifiers);
			Slate.ProcessMouseButtonUpEvent(UpEvent);
		}
		else // click = down + up
		{
			FPointerEvent DownEvent(PointerIndex, AbsPos, AbsPos, PressedForDown,
				Button, 0.0f, Modifiers);
			Slate.ProcessMouseButtonDownEvent(NullPlatformWindow, DownEvent);

			FPointerEvent UpEvent(PointerIndex, AbsPos, AbsPos, PressedForUpOrMove,
				Button, 0.0f, Modifiers);
			Slate.ProcessMouseButtonUpEvent(UpEvent);
		}

		return true;
	}

	/**
	 * Resolve the absolute screen centre of a UUserWidget instance (or one of
	 * its children) in the PIE world.
	 *
	 * @param WidgetClassFilter Class short name ('WBP_HandCard') or asset path
	 *                          ('/Game/UI/WBP_HandCard'); '_C' and path prefixes
	 *                          are tolerated.
	 * @param InnerWidgetName   Optional FName of a child widget inside the
	 *                          matched UUserWidget; empty targets the root.
	 * @param InstanceIndex     Which match to use when several instances exist.
	 * @param OutAbsCenter      Absolute screen centre on success.
	 * @param OutResolvedName   "OuterName/InnerName" for logging and assertions.
	 * @param OutError          Set on failure.
	 * @return true on success.
	 */
	static bool ResolveWidgetCenter(const FString& WidgetClassFilter,
		const FString& InnerWidgetName, int32 InstanceIndex,
		FVector2D& OutAbsCenter, FString& OutResolvedName, FString& OutError)
	{
		UWorld* PIEWorld = GetPIEWorld();
		if (!PIEWorld)
		{
			OutError = TEXT("No active PIE world");
			return false;
		}

		// TopLevelOnly=false so nested user widgets (e.g. WBP_HandCard inside a
		// HUD's hand container) are reached.
		TArray<UUserWidget*> AllUserWidgets;
		UWidgetBlueprintLibrary::GetAllWidgetsOfClass(PIEWorld, AllUserWidgets,
			UUserWidget::StaticClass(), /*TopLevelOnly=*/false);

		// Asset paths resolve to a generated class named "<Asset>_C"; strip the
		// suffix and any path so both forms compare equal.
		const FString FilterTrimmed = WidgetClassFilter.Replace(TEXT("_C"), TEXT(""), ESearchCase::CaseSensitive);
		FString FilterShort = FilterTrimmed;
		int32 LastSlash;
		if (FilterTrimmed.FindLastChar(TEXT('/'), LastSlash))
		{
			FilterShort = FilterTrimmed.RightChop(LastSlash + 1);
			int32 Dot;
			if (FilterShort.FindChar(TEXT('.'), Dot))
			{
				FilterShort = FilterShort.Left(Dot);
			}
		}

		TArray<UUserWidget*> Matches;
		for (UUserWidget* W : AllUserWidgets)
		{
			if (!W || !W->GetClass())
			{
				continue;
			}

			FString ClassName = W->GetClass()->GetName();
			if (ClassName.EndsWith(TEXT("_C")))
			{
				ClassName = ClassName.LeftChop(2);
			}

			if (ClassName.Equals(FilterShort, ESearchCase::IgnoreCase) ||
				W->GetClass()->GetPathName().Contains(FilterShort))
			{
				Matches.Add(W);
			}
		}

		if (Matches.Num() == 0)
		{
			OutError = FString::Printf(
				TEXT("No UUserWidget instance matches '%s' in PIE world (checked %d widgets)"),
				*WidgetClassFilter, AllUserWidgets.Num());
			return false;
		}
		if (InstanceIndex < 0 || InstanceIndex >= Matches.Num())
		{
			OutError = FString::Printf(
				TEXT("instance_index %d out of range (found %d matches for '%s')"),
				InstanceIndex, Matches.Num(), *WidgetClassFilter);
			return false;
		}

		UUserWidget* Picked = Matches[InstanceIndex];

		UWidget* Target = Picked;
		if (!InnerWidgetName.IsEmpty())
		{
			UWidget* Inner = Picked->GetWidgetFromName(FName(*InnerWidgetName));
			if (!Inner)
			{
				OutError = FString::Printf(
					TEXT("widget_name '%s' not found inside '%s'"),
					*InnerWidgetName, *Picked->GetName());
				return false;
			}
			Target = Inner;
		}

		const FGeometry& Geo = Target->GetCachedGeometry();
		const FVector2D AbsPos = FVector2D(Geo.GetAbsolutePosition());
		const FVector2D AbsSize = FVector2D(Geo.GetAbsoluteSize());
		if (AbsSize.IsNearlyZero())
		{
			// A zero-size widget has not been laid out (or is collapsed).
			// Dispatching at its "centre" would click whatever is behind it.
			OutError = FString::Printf(
				TEXT("Widget '%s' has zero cached geometry — not laid out yet?"),
				*Target->GetName());
			return false;
		}

		OutAbsCenter = AbsPos + AbsSize * 0.5;
		OutResolvedName = FString::Printf(TEXT("%s/%s"), *Picked->GetName(), *Target->GetName());
		return true;
	}
}

FMonolithActionResult FMonolithPieSlateInputActions::HandleInjectInput(
	const TSharedPtr<FJsonObject>& Params)
{
	// Step 1 — every sub-action needs a live PIE world.
	if (!MonolithPieSlateInput::GetPIEWorld())
	{
		return FMonolithActionResult::Error(
			TEXT("No active PIE session; start one via editor.start_pie first"));
	}

	// The sub-operation is carried in `op`, NOT `action`. The registry consumes
	// `action` to route the call and never forwards it to the handler, so a
	// discriminator named `action` would only work through the native MCP tool
	// wrapper (which re-merges a nested `params.action` after routing) and
	// silently fail for every raw JSON-RPC caller. Keep `action` as a fallback
	// read for that wrapper case only.
	FString Action;
	if (Params.IsValid())
	{
		Params->TryGetStringField(TEXT("op"), Action);
		if (Action.IsEmpty())
		{
			Params->TryGetStringField(TEXT("action"), Action);
		}
	}
	if (Action.IsEmpty())
	{
		return FMonolithActionResult::Error(FString::Printf(
			TEXT("Missing required param: op (one of mouse, click_widget, gamepad_button, gamepad_axis, get_focus)")));
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("applied"), Action);

	// --- mouse -------------------------------------------------------------
	if (Action.Equals(TEXT("mouse"), ESearchCase::IgnoreCase))
	{
		double InX = 0.0;
		double InY = 0.0;
		Params->TryGetNumberField(TEXT("x"), InX);
		Params->TryGetNumberField(TEXT("y"), InY);

		FString ButtonName;
		if (!Params->TryGetStringField(TEXT("button"), ButtonName) || ButtonName.IsEmpty())
		{
			ButtonName = TEXT("Left");
		}
		FString EventType;
		if (!Params->TryGetStringField(TEXT("event"), EventType) || EventType.IsEmpty())
		{
			EventType = TEXT("click");
		}
		FString CoordSpace;
		if (!Params->TryGetStringField(TEXT("coord_space"), CoordSpace) || CoordSpace.IsEmpty())
		{
			CoordSpace = TEXT("absolute");
		}

		FKey Button;
		if (!MonolithPieSlateInput::ResolveMouseButtonKey(ButtonName, Button))
		{
			return FMonolithActionResult::Error(FString::Printf(
				TEXT("Unknown button '%s'. Valid: Left, Right, Middle"), *ButtonName));
		}

		// 'absolute' is the historical contract (raw DPI-scaled screen pixels);
		// 'viewport' is the recommended frame for new callers because it is
		// independent of where the PIE window happens to sit.
		double X = InX;
		double Y = InY;
		if (CoordSpace.Equals(TEXT("viewport"), ESearchCase::IgnoreCase))
		{
			FVector2D Offset(0.0, 0.0);
			FString OffsetErr;
			if (!MonolithPieSlateInput::ResolveViewportAbsoluteOffset(Offset, OffsetErr))
			{
				return FMonolithActionResult::Error(OffsetErr);
			}
			X += Offset.X;
			Y += Offset.Y;
		}
		else if (!CoordSpace.Equals(TEXT("absolute"), ESearchCase::IgnoreCase))
		{
			return FMonolithActionResult::Error(FString::Printf(
				TEXT("Unknown coord_space '%s'. Valid: absolute, viewport"), *CoordSpace));
		}

		FString Err;
		if (!MonolithPieSlateInput::FireSlateMouseEvent(X, Y, Button, EventType, Err))
		{
			return FMonolithActionResult::Error(Err);
		}

		Data->SetStringField(TEXT("button"), ButtonName);
		Data->SetStringField(TEXT("event"), EventType);
		Data->SetStringField(TEXT("coord_space"), CoordSpace);
		Data->SetNumberField(TEXT("x"), InX);
		Data->SetNumberField(TEXT("y"), InY);
		Data->SetNumberField(TEXT("abs_x"), X);
		Data->SetNumberField(TEXT("abs_y"), Y);
		return FMonolithActionResult::Success(Data);
	}

	// --- click_widget ------------------------------------------------------
	if (Action.Equals(TEXT("click_widget"), ESearchCase::IgnoreCase))
	{
		FString WidgetClass;
		if (!Params->TryGetStringField(TEXT("widget_class"), WidgetClass) || WidgetClass.IsEmpty())
		{
			return FMonolithActionResult::Error(TEXT("Missing required param: widget_class"));
		}

		FString InnerName;
		Params->TryGetStringField(TEXT("widget_name"), InnerName);
		int32 InstanceIndex = 0;
		Params->TryGetNumberField(TEXT("instance_index"), InstanceIndex);

		FString ButtonName;
		if (!Params->TryGetStringField(TEXT("button"), ButtonName) || ButtonName.IsEmpty())
		{
			ButtonName = TEXT("Left");
		}
		FString EventType;
		if (!Params->TryGetStringField(TEXT("event"), EventType) || EventType.IsEmpty())
		{
			EventType = TEXT("click");
		}

		FKey Button;
		if (!MonolithPieSlateInput::ResolveMouseButtonKey(ButtonName, Button))
		{
			return FMonolithActionResult::Error(FString::Printf(
				TEXT("Unknown button '%s'. Valid: Left, Right, Middle"), *ButtonName));
		}

		FVector2D AbsCenter;
		FString ResolvedName;
		FString Err;
		if (!MonolithPieSlateInput::ResolveWidgetCenter(WidgetClass, InnerName, InstanceIndex,
			AbsCenter, ResolvedName, Err))
		{
			return FMonolithActionResult::Error(Err);
		}

		if (!MonolithPieSlateInput::FireSlateMouseEvent(AbsCenter.X, AbsCenter.Y, Button, EventType, Err))
		{
			return FMonolithActionResult::Error(Err);
		}

		Data->SetStringField(TEXT("widget_class"), WidgetClass);
		Data->SetStringField(TEXT("widget_name"), InnerName);
		Data->SetNumberField(TEXT("instance_index"), InstanceIndex);
		Data->SetStringField(TEXT("resolved_widget"), ResolvedName);
		Data->SetStringField(TEXT("button"), ButtonName);
		Data->SetStringField(TEXT("event"), EventType);
		Data->SetNumberField(TEXT("x"), AbsCenter.X);
		Data->SetNumberField(TEXT("y"), AbsCenter.Y);
		return FMonolithActionResult::Success(Data);
	}

	// --- gamepad_button ----------------------------------------------------
	if (Action.Equals(TEXT("gamepad_button"), ESearchCase::IgnoreCase))
	{
		FString ButtonName;
		if (!Params->TryGetStringField(TEXT("button"), ButtonName) || ButtonName.IsEmpty())
		{
			return FMonolithActionResult::Error(TEXT("Missing required param: button"));
		}

		FString EventType;
		if (!Params->TryGetStringField(TEXT("event"), EventType) || EventType.IsEmpty())
		{
			EventType = TEXT("click");
		}

		FName KeyName;
		FString ResolveError;
		if (!MonolithPieSlateInput::ResolveGamepadKeyName(ButtonName, KeyName, ResolveError))
		{
			return FMonolithActionResult::Error(ResolveError);
		}

		if (!FSlateApplication::IsInitialized())
		{
			return FMonolithActionResult::Error(TEXT("FSlateApplication not initialized"));
		}

		// 'click' must send press AND release: SButton's default PressMethod is
		// DownAndUp, and ExecuteOnClick is dispatched from OnKeyUp gated on
		// bWasPressed. A press-only "click" therefore clicks nothing, silently —
		// do not simplify this to a single press.
		const bool bSendPress = EventType.Equals(TEXT("press"), ESearchCase::IgnoreCase) ||
			EventType.Equals(TEXT("click"), ESearchCase::IgnoreCase);
		const bool bSendRelease = EventType.Equals(TEXT("release"), ESearchCase::IgnoreCase) ||
			EventType.Equals(TEXT("click"), ESearchCase::IgnoreCase);

		if (!bSendPress && !bSendRelease)
		{
			return FMonolithActionResult::Error(FString::Printf(
				TEXT("Unknown event '%s'. Valid: press, release, click"), *EventType));
		}

		FSlateApplication& Slate = FSlateApplication::Get();
		const FPlatformUserId User = MonolithPieSlateInput::GetInjectionPlatformUser();
		const FInputDeviceId Device = MonolithPieSlateInput::GetInjectionInputDevice();

		bool bPressHandled = false;
		bool bReleaseHandled = false;
		if (bSendPress)
		{
			bPressHandled = Slate.OnControllerButtonPressed(KeyName, User, Device, /*bIsRepeat=*/false);
		}
		if (bSendRelease)
		{
			bReleaseHandled = Slate.OnControllerButtonReleased(KeyName, User, Device, /*bIsRepeat=*/false);
		}

		// 'handled' is informational, not a failure signal: Slate reporting
		// Unhandled is a legitimate observation (nothing focused consumed the
		// key), not a transport error.
		Data->SetStringField(TEXT("button"), ButtonName);
		Data->SetStringField(TEXT("resolved_key"), KeyName.ToString());
		Data->SetStringField(TEXT("event"), EventType);
		Data->SetBoolField(TEXT("press_handled"), bPressHandled);
		Data->SetBoolField(TEXT("release_handled"), bReleaseHandled);
		Data->SetBoolField(TEXT("handled"), bPressHandled || bReleaseHandled);
		Data->SetNumberField(TEXT("user_index"), User.GetInternalId());
		return FMonolithActionResult::Success(Data);
	}

	// --- gamepad_axis ------------------------------------------------------
	if (Action.Equals(TEXT("gamepad_axis"), ESearchCase::IgnoreCase))
	{
		FString AxisName;
		if (!Params->TryGetStringField(TEXT("axis"), AxisName) || AxisName.IsEmpty())
		{
			return FMonolithActionResult::Error(TEXT("Missing required param: axis"));
		}

		double Value = 1.0;
		Params->TryGetNumberField(TEXT("value"), Value);

		FName KeyName;
		FString ResolveError;
		if (!MonolithPieSlateInput::ResolveGamepadKeyName(AxisName, KeyName, ResolveError))
		{
			return FMonolithActionResult::Error(ResolveError);
		}

		if (!FSlateApplication::IsInitialized())
		{
			return FMonolithActionResult::Error(TEXT("FSlateApplication not initialized"));
		}

		// Values outside -1..1 are not rejected — triggers are 0..1 and callers
		// may legitimately probe clamping — but they are echoed back so an
		// out-of-range mistake is visible.
		FSlateApplication& Slate = FSlateApplication::Get();
		const FPlatformUserId User = MonolithPieSlateInput::GetInjectionPlatformUser();
		const FInputDeviceId Device = MonolithPieSlateInput::GetInjectionInputDevice();

		const bool bHandled = Slate.OnControllerAnalog(KeyName, User, Device, static_cast<float>(Value));

		// Deliberately no auto-zero: a caller may need to hold the stick across
		// several observed frames. Send value 0 to release.
		Data->SetStringField(TEXT("axis"), AxisName);
		Data->SetStringField(TEXT("resolved_key"), KeyName.ToString());
		Data->SetNumberField(TEXT("value"), Value);
		Data->SetBoolField(TEXT("handled"), bHandled);
		Data->SetNumberField(TEXT("user_index"), User.GetInternalId());
		return FMonolithActionResult::Success(Data);
	}

	// --- get_focus ---------------------------------------------------------
	if (Action.Equals(TEXT("get_focus"), ESearchCase::IgnoreCase))
	{
		if (!FSlateApplication::IsInitialized())
		{
			return FMonolithActionResult::Error(TEXT("FSlateApplication not initialized"));
		}

		const int32 UserIndex = MonolithPieSlateInput::GetInjectionUserIndex();
		TSharedPtr<SWidget> Focused =
			FSlateApplication::Get().GetUserFocusedWidget(static_cast<uint32>(UserIndex));

		Data->SetNumberField(TEXT("user_index"), UserIndex);

		// Empty focus is a SUCCESS with is_null=true, not an error: callers
		// assert on "nothing focused" as an observed state, and an error result
		// would make that indistinguishable from a transport failure.
		if (!Focused.IsValid())
		{
			Data->SetStringField(TEXT("type"), FString());
			Data->SetStringField(TEXT("name"), FString());
			Data->SetStringField(TEXT("path"), FString());
			Data->SetBoolField(TEXT("is_null"), true);
			return FMonolithActionResult::Success(Data);
		}

		// Slate widgets carry no universally reliable name. Prefer the UMG-side
		// FName (FReflectionMetaData, editor builds only), then the author tag,
		// then the type name; report which source won so a caller can tell a
		// real name from a fallback.
		const FString TypeName = Focused->GetTypeAsString();

		FString Name;
		FString NameSource;
		if (TSharedPtr<FReflectionMetaData> Meta = Focused->GetMetaData<FReflectionMetaData>())
		{
			if (!Meta->Name.IsNone())
			{
				Name = Meta->Name.ToString();
				NameSource = TEXT("reflection_metadata");
			}
		}
		if (Name.IsEmpty())
		{
			const FName Tag = Focused->GetTag();
			if (!Tag.IsNone())
			{
				Name = Tag.ToString();
				NameSource = TEXT("tag");
			}
		}
		if (Name.IsEmpty())
		{
			Name = TypeName;
			NameSource = TEXT("type");
		}

		Data->SetStringField(TEXT("type"), TypeName);
		Data->SetStringField(TEXT("name"), Name);
		Data->SetStringField(TEXT("name_source"), NameSource);
		Data->SetStringField(TEXT("path"), MonolithPieSlateInput::DescribeWidgetPath(Focused));
		Data->SetStringField(TEXT("readable_location"), Focused->GetReadableLocation());
		Data->SetBoolField(TEXT("is_null"), false);
		return FMonolithActionResult::Success(Data);
	}

	return FMonolithActionResult::Error(FString::Printf(
		TEXT("Unknown action '%s'. Valid: mouse, click_widget, gamepad_button, gamepad_axis, get_focus"),
		*Action));
}
// =============================================================================
//  Registration
// =============================================================================

void FMonolithPieSlateInputActions::RegisterActions(FMonolithToolRegistry& Registry)
{
	Registry.RegisterAction(TEXT("editor"), TEXT("pie_slate_input"),
		TEXT("Inject input into a live PIE session at the Slate layer — the layer UMG actually consumes. MUTATES LIVE PIE STATE. "
		     "op=mouse: synthetic pointer event at screen coords (x,y; coord_space=absolute|viewport, event=click|down|up|move, button=Left|Right|Middle). "
		     "op=click_widget: resolve a UUserWidget instance by class short name or asset path (instance_index, optional inner widget_name) and click its centre — use this for UMG buttons and hand cards, because PlayerInput-level key injection never reaches widgets. "
		     "op=gamepad_button: controller button through FSlateApplication::OnControllerButtonPressed/Released (button=short FGamepadKeyNames name or full FKey name; event=click|press|release). Drives the CommonUI focus path as a physical pad would (ADR-0036). "
		     "op=gamepad_axis: drive an analog axis through OnControllerAnalog (axis, value; not auto-zeroed — send value 0 to release). "
		     "op=get_focus: read back the widget holding Slate focus for the primary platform user. Returns is_null=true (a successful observation, NOT an error) when nothing is focused. "
		     "All sub-actions require a running PIE session; returns a clean error otherwise."),
		FMonolithActionHandler::CreateStatic(&FMonolithPieSlateInputActions::HandleInjectInput),
		FParamSchemaBuilder()
			.Required(TEXT("op"), TEXT("string"), TEXT("Sub-operation: mouse | click_widget | gamepad_button | gamepad_axis | get_focus"))
			.Optional(TEXT("x"), TEXT("number"), TEXT("mouse: screen X (DPI-scaled pixels)"), TEXT("0"))
			.Optional(TEXT("y"), TEXT("number"), TEXT("mouse: screen Y (DPI-scaled pixels)"), TEXT("0"))
			.Optional(TEXT("button"), TEXT("string"), TEXT("mouse/click_widget: Left | Right | Middle. gamepad_button: short FGamepadKeyNames name (FaceButtonBottom, DPadUp, ...) or full FKey name"), TEXT("Left"))
			.Optional(TEXT("event"), TEXT("string"), TEXT("mouse/click_widget: click | down | up | move. gamepad_button: click | press | release"), TEXT("click"))
			.Optional(TEXT("coord_space"), TEXT("string"), TEXT("mouse: absolute (default, DPI-scaled screen pixels) or viewport (PIE viewport relative)"), TEXT("absolute"))
			.Optional(TEXT("widget_class"), TEXT("string"), TEXT("click_widget: UUserWidget class short name ('WBP_HandCard') or asset path"))
			.Optional(TEXT("widget_name"), TEXT("string"), TEXT("click_widget: optional inner widget FName inside the matched UUserWidget; omit to click the root"))
			.Optional(TEXT("instance_index"), TEXT("number"), TEXT("click_widget: which match to pick when several instances exist"), TEXT("0"))
			.Optional(TEXT("axis"), TEXT("string"), TEXT("gamepad_axis: short FGamepadKeyNames axis name (LeftAnalogX, LeftTriggerAnalog, ...) or full FKey name"))
			.Optional(TEXT("value"), TEXT("number"), TEXT("gamepad_axis: analog value to drive (default 1.0; send 0 to release)"), TEXT("1.0"))
			.Build());
}
