// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Traits/WFEditedText.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "Internationalization/Text.h"
#include "Misc/Crc.h"
#include "Misc/Optional.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/TypeHash.h"
#include "Templates/UnrealTemplate.h"
#include "Traits/WFWidgetWatcher.h"
#include "UObject/NameTypes.h"
#include "Widgets/Input/SEditableText.h"
#include "Widgets/SWidget.h"
#include "Widgets/Text/SMultiLineEditableText.h"

namespace UE::WidgetFinder::Private
{
	namespace EditedText
	{
		/** Covers all that is stored for Editable: committing the typed text changes only the bound one, and a password is stored as a mask. */
		template <typename EditableType>
		static uint32 HashStoredText(const EditableType& Editable)
		{
			const uint32 Hash = HashCombineFast(GetTypeHash(Editable.IsTextPassword()), FCrc::StrCrc32(*GetShownText(Editable, Editable.IsTextReadOnly())));
			return HashCombineFast(Hash, FCrc::StrCrc32(*FTextInspector::GetSourceStringRef(Editable.GetText())));
		}

		/** A hash of the text stored for Widget, so that a typed password is not kept. Unset when Widget is not an editable text. */
		static TOptional<uint32> HashText(const SWidget& Widget)
		{
			const FName ClassName = Widget.GetWidgetClass().GetWidgetType();
			if (ClassName == SEditableText::StaticWidgetClass().GetWidgetType())
			{
				return HashStoredText(static_cast<const SEditableText&>(Widget));
			}
			if (ClassName == SMultiLineEditableText::StaticWidgetClass().GetWidgetType())
			{
				return HashStoredText(static_cast<const SMultiLineEditableText&>(Widget));
			}
			return {};
		}

		/** Reports an editable text and the box around it, which stores the same text. */
		static void ReportWithBox(const SWidget& EditableText, TFunctionRef<void(const SWidget&)> OnChanged)
		{
			static const FLazyName NAME_SEditableTextBox = "SEditableTextBox";
			static const FLazyName NAME_SMultiLineEditableTextBox = "SMultiLineEditableTextBox";

			OnChanged(EditableText);
			for (TSharedPtr<SWidget> Parent = EditableText.GetParentWidget(); Parent.IsValid(); Parent = Parent->GetParentWidget())
			{
				if (Parent->GetType() == NAME_SEditableTextBox || Parent->GetType() == NAME_SMultiLineEditableTextBox)
				{
					OnChanged(*Parent);
					return;
				}
			}
		}

		/**
		 * Watches the text of the widget each user has focused, the only one that user types in.
		 * Virtual users count too: a widget in the world gets its input from one.
		 * The one losing focus is reported too, as it drops a typed text that is not committed. The box around it is only
		 * invalidated through its border, which Slate does not update when losing focus also collapses the box.
		 */
		class FWatcher final : public IWidgetWatcher
		{
		public:
			//~ Begin IWidgetWatcher
			virtual void BeginExtraction(const SWidget& Widget) override
			{
			}

			virtual void EndExtraction(const SWidget& Widget) override
			{
			}

			virtual void FindChanged(TFunctionRef<void(const SWidget&)> OnChanged) override
			{
				TArray<FFocusedText> Focused;
				if (FSlateApplication::IsInitialized())
				{
					FSlateApplication::Get().ForEachUser([&Focused](FSlateUser& User)
					{
						const TSharedPtr<const SWidget> Widget = User.GetFocusedWidget();
						if (!Widget.IsValid() || Contains(Focused, Widget))
						{
							return;
						}
						const TOptional<uint32> Hash = HashText(*Widget);
						if (Hash.IsSet())
						{
							Focused.Add({ Widget, Hash.GetValue() });
						}
					}, /*bIncludeVirtualUsers*/ true);
				}

				for (const FFocusedText& Previous : LastFocused)
				{
					const TSharedPtr<const SWidget> Widget = Previous.Widget.Pin();
					if (Widget.IsValid() && !Contains(Focused, Widget))
					{
						ReportWithBox(*Widget, OnChanged);
					}
				}
				for (const FFocusedText& Current : Focused)
				{
					const TSharedPtr<const SWidget> Widget = Current.Widget.Pin();
					if (Widget.IsValid() && !LastFocused.Contains(Current))
					{
						ReportWithBox(*Widget, OnChanged);
					}
				}
				LastFocused = MoveTemp(Focused);
			}

			virtual void Forget(const SWidget& Widget) override
			{
			}

			virtual void Reset() override
			{
				LastFocused.Reset();
			}
			//~ End IWidgetWatcher

		private:
			/** A focused editable text and the hash of its text. */
			struct FFocusedText
			{
				TWeakPtr<const SWidget> Widget;
				uint32 Hash = 0;

				bool operator==(const FFocusedText& Other) const
				{
					return Widget == Other.Widget && Hash == Other.Hash;
				}
			};

			static bool Contains(const TArray<FFocusedText>& Texts, const TSharedPtr<const SWidget>& Widget)
			{
				return Texts.ContainsByPredicate([&Widget](const FFocusedText& Text) { return Text.Widget == Widget; });
			}

			/** The focused editable texts at the last flush. */
			TArray<FFocusedText> LastFocused;
		};
	}

	IWidgetWatcher& GetEditedTextWatcher()
	{
		static EditedText::FWatcher Instance;
		return Instance;
	}
}
