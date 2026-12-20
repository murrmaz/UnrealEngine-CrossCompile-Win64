// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MetasoundEditorSubsystem.h"

#include "Algo/AnyOf.h"
#include "Algo/Sort.h"
#include "Algo/Transform.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AudioEditorScriptingUtils.h"
#include "AudioParameter.h"
#include "AudioWidgetsEnums.h"
#include "Containers/Set.h"
#include "DocumentTemplates/MetasoundFrontendPresetTemplate.h"
#include "DSP/Dsp.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Editor.h"
#include "FileHelpers.h"
#include "GraphEditorSettings.h"
#include "HAL/IConsoleManager.h"
#include "IAssetTools.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/MetasoundFrontendInterfaceRegistry.h"
#include "Interfaces/MetasoundInputFormatInterfaces.h"
#include "Interfaces/MetasoundOutputFormatInterfaces.h"
#include "Internationalization/Text.h"
#include "Internationalization/TextNamespaceUtil.h"
#include "Internationalization/TextPackageNamespaceUtil.h"
#include "Math/UnrealMathUtility.h"
#include "Metasound.h"
#include "MetasoundAssetBase.h"
#include "MetasoundAssetKey.h"
#include "MetasoundAssetManager.h"
#include "MetasoundBuilderBase.h"
#include "MetasoundBuilderSubsystem.h"
#include "MetasoundDocumentBuilderRegistry.h"
#include "MetasoundDocumentInterface.h"
#include "MetasoundEditor.h"
#include "MetasoundEditorGraph.h"
#include "MetasoundEditorGraphBuilder.h"
#include "MetasoundEditorGraphCommentNode.h"
#include "MetasoundEditorGraphLayout.h"
#include "MetasoundEditorGraphMemberDefaults.h"
#include "MetasoundEditorGraphNode.h"
#include "MetasoundEditorGraphTypes.h"
#include "MetasoundEditorLiteralValue.h"
#include "MetasoundEditorModule.h"
#include "MetasoundEditorNodeClassList.h"
#include "MetasoundEditorScriptErrors.h"
#include "MetasoundEditorSettings.h"
#include "MetasoundEnum.h"
#include "MetasoundFactory.h"
#include "MetasoundFrontendDataTypeRegistry.h"
#include "MetasoundFrontendDocument.h"
#include "MetasoundFrontendDocumentBuilder.h"
#include "MetasoundFrontendDocumentIdGenerator.h"
#include "MetasoundFrontendDocumentModifyDelegates.h"
#include "MetasoundFrontendGraphLinter.h"
#include "MetasoundFrontendPages.h"
#include "MetasoundFrontendSearchEngine.h"
#include "MetasoundLiteral.h"
#include "MetasoundSettings.h"
#include "MetasoundSource.h"
#include "MetasoundTrigger.h"
#include "MetasoundUObjectRegistry.h"
#include "MetasoundVariableNodes.h"
#include "Misc/Char.h"
#include "Misc/EnumRange.h"
#include "Misc/Guid.h"
#include "Misc/PathViews.h"
#include "Modules/ModuleManager.h"
#include "NodeTemplates/MetasoundFrontendNodeTemplateInput.h"
#include "ObjectTools.h"
#include "SAudioRadialSlider.h"
#include "ScopedTransaction.h"
#include "Templates/Function.h"
#include "Templates/ValueOrError.h"
#include "UObject/Package.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MetasoundEditorGraphTypes)

#define LOCTEXT_NAMESPACE "MetaSoundEditorSubsystemAsset"

namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private
{
	using namespace UE::Audio::EditorScripting;
	using namespace UE::Audio::MetaSoundEditorScripting;

	enum class EAssetAccess : uint8
	{
		Read,
		Write,
		WriteMetadata,
		WritePresetInputDefault,
	};

	class FAssetEditTransaction
	{
	public:
		FAssetEditTransaction(const UObject& Asset, const FText& Description)
			: Package(Asset.GetPackage())
			, bWasPackageDirty(Package->IsDirty())
			, bOwnsTransaction(GEditor && !GEditor->IsTransactionActive())
			, Transaction(Description)
		{
		}

		void Cancel()
		{
			CancelAfterPartialEdit();
			Package->SetDirtyFlag(bWasPackageDirty);
		}

		void CancelAfterPartialEdit()
		{
			if (bOwnsTransaction)
			{
				Transaction.Cancel();
			}
		}

	private:
		UPackage* const Package;
		const bool bWasPackageDirty;
		const bool bOwnsTransaction;
		FScopedTransaction Transaction;
	};

	FString MakeMissingParentError(const UObject& MetaSound)
	{
		return FString::Printf(TEXT("'%s' is a preset, but its parent is missing"), *ToDisplayPath(&MetaSound));
	}

	TValueOrError<void, FString> CheckPresetCanFollowParent(const UObject& MetaSound, const FMetaSoundFrontendDocumentBuilder& DocBuilder)
	{
		using namespace Metasound::Frontend;

		const FPresetTemplate* PresetTemplate = DocBuilder.GetConstTemplateAs<FPresetTemplate>();
		UObject* ParentObject = PresetTemplate ? PresetTemplate->Parent.GetObject() : nullptr;
		const FMetasoundAssetBase* ParentAsset = ParentObject ? IMetaSoundAssetManager::GetChecked().GetAsAsset(*ParentObject) : nullptr;
		if (!ParentAsset)
		{
			return MakeError(MakeMissingParentError(MetaSound));
		}
		if (ParentObject == &MetaSound)
		{
			return MakeError(FString::Printf(TEXT("'%s' can't follow its parent: it is its own parent"), *ToDisplayPath(&MetaSound)));
		}
		const UClass& BaseClass = DocBuilder.GetConstDocumentInterfaceChecked().GetBaseMetaSoundUClass();
		if (!ParentObject || !ParentObject->IsA(&BaseClass))
		{
			return MakeError(FString::Printf(TEXT("'%s' can't follow its parent: a %s preset needs a %s parent"),
				*ToDisplayPath(&MetaSound), *BaseClass.GetName(), *BaseClass.GetName()));
		}
		static const IConsoleVariable* EnforceReferenceable = IConsoleManager::Get().FindConsoleVariable(TEXT("au.MetaSound.EnforcePresetParentReferenceable"));
		const bool bIsReferenceable = EnumHasAnyFlags(ParentAsset->GetConstDocumentChecked().RootGraph.Metadata.GetAccessFlags(), EMetasoundFrontendClassAccessFlags::Referenceable);
		if (EnforceReferenceable && EnforceReferenceable->GetBool() && !bIsReferenceable)
		{
			return MakeError(FString::Printf(TEXT("'%s' can't follow its parent: the parent doesn't have the %s access flag, and au.MetaSound.EnforcePresetParentReferenceable is on"),
				*ToDisplayPath(&MetaSound), *LexToString(EMetasoundFrontendClassAccessFlags::Referenceable)));
		}
		return MakeValue();
	}

	void SyncPresetWithParent(const UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, TSet<const UObject*>& SyncedPresets)
	{
		using namespace Metasound::Frontend;

		bool bAlreadySynced = false;
		SyncedPresets.Add(&MetaSound, &bAlreadySynced);
		if (bAlreadySynced || !DocBuilder.IsPreset() || CheckPresetCanFollowParent(MetaSound, DocBuilder).HasError())
		{
			return;
		}
		UObject* ParentObject = DocBuilder.GetConstTemplateAs<FPresetTemplate>()->Parent.GetObject();
		const FMetasoundFrontendDocument& ParentDocument = IMetaSoundAssetManager::GetChecked().GetAsAsset(*ParentObject)->GetConstDocumentChecked();
		const UScriptStruct* ParentTemplateStruct = ParentDocument.Template.GetScriptStruct();
		if (ParentTemplateStruct && ParentTemplateStruct->IsChildOf(FPresetTemplate::StaticStruct()) && ParentObject->IsAsset())
		{
			SyncPresetWithParent(*ParentObject, Metasound::Engine::FDocumentBuilderRegistry::GetChecked().FindOrBeginBuilding(*ParentObject).GetBuilder(), SyncedPresets);
		}
		DocBuilder.ConfigureDocument();
	}

	TValueOrError<UMetaSoundBuilderBase*, FString> FindAssetBuilder(UObject* MetaSound, EAssetAccess Access)
	{
		if (!MetaSound)
		{
			return MakeError(TEXT("MetaSound must not be None"));
		}
		if (!MetaSound->GetClass()->ImplementsInterface(UMetaSoundDocumentInterface::StaticClass()))
		{
			return MakeError(FString::Printf(TEXT("'%s' is a %s, not a MetaSound"), *ToDisplayPath(MetaSound), *MetaSound->GetClass()->GetName()));
		}
		// Asset builders are found by asset; a transient MetaSound's builder is owned by whoever created it.
		if (!MetaSound->IsAsset())
		{
			return MakeError(FString::Printf(TEXT("'%s' is not an asset"), *MetaSound->GetPathName()));
		}
		TValueOrError<void, FString> AccessCheck = Access == EAssetAccess::Read ? CheckReadAccess(*MetaSound) : CheckWriteAccess(*MetaSound);
		if (AccessCheck.HasError())
		{
			return MakeError(AccessCheck.StealError());
		}
		if (Access != EAssetAccess::Read && Metasound::Editor::IsMetaSoundAssetExternallyReferenceable(MetaSound))
		{
			return MakeError(FString::Printf(TEXT("'%s' is %s, so its %s locked. Duplicate it to make an editable copy"),
				*ToDisplayPath(MetaSound), *AssetAccessSpecifierAsText(MetaSound->GetPackage()->GetAssetAccessSpecifier()).ToString(),
				Access == EAssetAccess::WriteMetadata ? TEXT("metadata is") : TEXT("graph is")));
		}
		UMetaSoundBuilderBase& Builder = Metasound::Engine::FDocumentBuilderRegistry::GetChecked().FindOrBeginBuilding(*MetaSound);
		const bool bIsPreset = Builder.GetConstBuilder().IsPreset();
		const bool bWritesGraph = Access == EAssetAccess::Write || (Access == EAssetAccess::WritePresetInputDefault && !bIsPreset);
		if (bWritesGraph
			&& FModuleManager::GetModuleChecked<Metasound::Editor::IMetasoundEditorModule>(Metasound::Editor::IMetasoundEditorModule::ModuleName).IsRestrictedMode())
		{
			return MakeError(TEXT("MetaSound graphs can't be edited in restricted (preset-only) mode"));
		}
		if (Access == EAssetAccess::Write && bIsPreset)
		{
			return MakeError(FString::Printf(TEXT("'%s' is a preset; its graph is rebuilt from its parent, so it can't be edited"), *ToDisplayPath(MetaSound)));
		}
		if (const UScriptStruct* TemplateStruct = Builder.GetConstBuilder().GetConstDocumentTemplate().GetScriptStruct();
			TemplateStruct && bWritesGraph)
		{
			return MakeError(FString::Printf(TEXT("'%s' uses the %s template; its graph is rebuilt from the template, so it can't be edited"),
				*ToDisplayPath(MetaSound), *TemplateStruct->GetDisplayNameText().ToString()));
		}
		if (bIsPreset)
		{
			TSet<const UObject*> SyncedPresets;
			SyncPresetWithParent(*MetaSound, Builder.GetBuilder(), SyncedPresets);
		}
		return MakeValue(&Builder);
	}

	TValueOrError<const FMetaSoundPageSettings*, FString> FindPageSettings(FName PageName)
	{
		const UMetaSoundSettings* Settings = GetDefault<UMetaSoundSettings>();
		check(Settings);
		if (const FMetaSoundPageSettings* PageSettings = Settings->FindPageSettings(PageName))
		{
			return MakeValue(PageSettings);
		}
		return MakeError(FString::Printf(TEXT("'%s' is not a page declared in the MetaSound project settings. Pages: %s"),
			*PageName.ToString(), *FString::JoinBy(UMetaSoundSettings::GetPageNames(), TEXT(", "), [](FName Name) { return Name.ToString(); })));
	}

	TValueOrError<const FMetaSoundPageSettings*, FString> FindGraphPageSettings(const FMetaSoundFrontendDocumentBuilder& Builder, FName PageName)
	{
		TValueOrError<const FMetaSoundPageSettings*, FString> PageSettings = FindPageSettings(PageName);
		if (PageSettings.HasValue() && Builder.FindGraphPageIndex(PageSettings.GetValue()->UniqueId) == INDEX_NONE)
		{
			return MakeError(FString::Printf(TEXT("'%s' has no graph for page '%s'"),
				*ToDisplayPath(&Builder.CastDocumentObjectChecked<UObject>()), *PageName.ToString()));
		}
		return PageSettings;
	}

	TValueOrError<const FMetasoundFrontendClassInput*, FString> FindGraphInput(const FMetaSoundFrontendDocumentBuilder& Builder, FName InputName)
	{
		if (const FMetasoundFrontendClassInput* Input = Builder.FindGraphInput(InputName))
		{
			return MakeValue(Input);
		}
		return MakeError(FString::Printf(TEXT("'%s' has no graph input '%s'"),
			*ToDisplayPath(&Builder.CastDocumentObjectChecked<UObject>()), *InputName.ToString()));
	}

	TValueOrError<void, FString> CheckTypeTakesValue(const FString& Subject, FName DataType, const FString& Value)
	{
		if (!Metasound::Editor::CanDataTypeHaveDefault(DataType) && !Value.IsEmpty())
		{
			return MakeError(FString::Printf(TEXT("%s takes no value. Its type, %s, has none"), *Subject, *DataType.ToString()));
		}
		return MakeValue();
	}

	// As the editor's Members panel decides it: a declared interface has a member of the same name and type.
	FName FindOwningInterface(
		const FMetasoundFrontendDocument& Document,
		const FMetasoundFrontendVertex& Vertex,
		EMetasoundFrontendClassType MemberType,
		FMetasoundFrontendInterface* OutInterface = nullptr)
	{
		const Metasound::Frontend::IInterfaceRegistry& Registry = Metasound::Frontend::IInterfaceRegistry::Get();
		auto IsMember = [&Vertex](const FMetasoundFrontendVertex& InterfaceMember) { return FMetasoundFrontendVertex::IsFunctionalEquivalent(Vertex, InterfaceMember); };
		for (const FMetasoundFrontendVersion& Version : Document.Interfaces)
		{
			FMetasoundFrontendInterface Interface;
			if (!Registry.FindInterface(Version, Interface))
			{
				continue;
			}
			const bool bFound = MemberType == EMetasoundFrontendClassType::Input
				? Interface.Inputs.ContainsByPredicate(IsMember)
				: Interface.Outputs.ContainsByPredicate(IsMember);
			if (bFound)
			{
				if (OutInterface)
				{
					*OutInterface = MoveTemp(Interface);
				}
				return Version.Name;
			}
		}
		return NAME_None;
	}

	FMetaSoundGraphMember MakeMember(const FMetasoundFrontendDocument& Document, const FMetasoundFrontendClassVertex& Vertex, EMetasoundFrontendClassType MemberType)
	{
		FMetaSoundGraphMember Member;
		Member.Name = Vertex.Name;
		Member.DataType = Vertex.TypeName;
		Member.bIsConstructor = Vertex.AccessType == EMetasoundFrontendVertexAccessType::Value;
		Member.InterfaceName = FindOwningInterface(Document, Vertex, MemberType);
		Member.DisplayName = Vertex.Metadata.GetDisplayName();
		Member.Description = Vertex.Metadata.GetDescription();
		Member.SortOrder = Vertex.Metadata.SortOrderIndex;
		Member.bIsAdvancedDisplay = Vertex.Metadata.bIsAdvancedDisplay;
		return Member;
	}

	FMetaSoundGraphInputPageDefault MakePageDefault(const FMetasoundFrontendClassInput& Input, const FMetasoundFrontendLiteral& Value, FName PageName)
	{
		FMetaSoundGraphInputPageDefault Default;
		Default.InputName = Input.Name;
		Default.DataType = Input.TypeName;
		Default.Value = Metasound::Editor::FormatDefaultValue(Input.TypeName, Value);
		Default.PageName = PageName;
		return Default;
	}

	// Tells an open asset editor to resync the input's member, as its details panel does after an edit.
	void MarkGraphInputModified(UObject& MetaSound, const FMetasoundFrontendClassInput& Input)
	{
		if (FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(&MetaSound))
		{
			AssetBase->GetModifyContext().AddMemberIDsModified({ Input.NodeID });
		}
	}

	bool OverridesDefault(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetasoundFrontendClassInput& Input)
	{
		using namespace Metasound::Frontend;

		const FPresetVertexMetadata* Metadata = DocBuilder.IsPreset() ? DocBuilder.FindConstVertexMetadata<FPresetVertexMetadata>(Input.NodeID) : nullptr;
		return Metadata && Metadata->bOverrideInheritedDefault;
	}

	TValueOrError<const Metasound::Frontend::FPresetVertexMetadata*, FString> FindOverridablePresetInput(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetasoundFrontendClassInput& Input)
	{
		using namespace Metasound;
		using namespace Metasound::Frontend;

		if (Input.TypeName == GetMetasoundDataTypeName<FTrigger>())
		{
			return MakeError(FString::Printf(TEXT("'%s' is a Trigger input. A Trigger has no value, so it always follows the parent"), *Input.Name.ToString()));
		}
		if (const FName InterfaceName = FindOwningInterface(DocBuilder.GetConstDocumentChecked(), Input, EMetasoundFrontendClassType::Input); !InterfaceName.IsNone())
		{
			return MakeError(FString::Printf(TEXT("'%s' belongs to interface '%s', so it always follows the parent"), *Input.Name.ToString(), *InterfaceName.ToString()));
		}
		const FPresetVertexMetadata* Metadata = DocBuilder.FindConstVertexMetadata<FPresetVertexMetadata>(Input.NodeID);
		if (!Metadata)
		{
			return MakeError(FString::Printf(TEXT("'%s' stores no default value, so it always follows the parent"), *Input.Name.ToString()));
		}
		return MakeValue(Metadata);
	}

	TValueOrError<void, FString> SetPresetInputOverridesDefault(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, FName InputName, bool bOverridesDefault)
	{
		using namespace Metasound::Frontend;

		if (!DocBuilder.IsPreset())
		{
			return MakeError(FString::Printf(TEXT("'%s' isn't a preset, so its inputs have no parent value to follow"), *ToDisplayPath(&MetaSound)));
		}
		const FMetasoundFrontendClassInput* Input = DocBuilder.FindGraphInput(InputName);
		if (!Input)
		{
			return MakeError(FString::Printf(TEXT("'%s' has no graph input '%s'"), *ToDisplayPath(&MetaSound), *InputName.ToString()));
		}
		const TValueOrError<const FPresetVertexMetadata*, FString> Metadata = FindOverridablePresetInput(DocBuilder, *Input);
		if (Metadata.HasError())
		{
			return MakeError(Metadata.GetError());
		}
		if (Metadata.GetValue()->bOverrideInheritedDefault == bOverridesDefault)
		{
			return MakeValue();
		}
		const FMetasoundFrontendLiteral* DefaultPageValue = Input->FindConstDefault(DefaultPageID);
		if (bOverridesDefault && !DefaultPageValue)
		{
			return MakeError(FString::Printf(TEXT("'%s' has no Default page value to keep"), *InputName.ToString()));
		}
		if (!bOverridesDefault)
		{
			const TValueOrError<void, FString> ParentCheck = CheckPresetCanFollowParent(MetaSound, DocBuilder);
			if (ParentCheck.HasError())
			{
				return MakeError(ParentCheck.GetError());
			}
		}

		const FScopedTransaction Transaction(FText::Format(bOverridesDefault
				? LOCTEXT("OverrideGraphInputDefault", "Override '{0}' Inherited Default")
				: LOCTEXT("ResetGraphInputToInheritedDefault", "Reset '{0}' to Inherited Default"),
			FText::FromName(InputName)));
		MetaSound.Modify();
		MarkGraphInputModified(MetaSound, *Input);
		if (bOverridesDefault)
		{
			DocBuilder.SetGraphInputDefault(InputName, *DefaultPageValue, &DefaultPageID);
		}
		else
		{
			DocBuilder.ResetGraphInputDefault(InputName);
			DocBuilder.ConfigureDocument();
		}
		Metasound::Editor::FGraphBuilder::RegisterGraphWithFrontend(MetaSound);
		return MakeValue();
	}

	bool CanGraphMemberUseDataType(FName DataTypeName)
	{
		using namespace Metasound::Editor;
		using namespace Metasound::Frontend;

		const IDataTypeRegistry& Registry = IDataTypeRegistry::Get();
		FDataTypeRegistryInfo Info;
		if (!Registry.IsRegistered(DataTypeName) || !Registry.GetDataTypeInfo(DataTypeName, Info))
		{
			return false;
		}
		if (!Info.bIsArrayType)
		{
			return FGraphBuilder::IsGraphMemberDataType(Info);
		}
		const FName ElementTypeName = Metasound::CreateElementTypeNameFromArrayTypeName(DataTypeName);
		FDataTypeRegistryInfo ElementInfo;
		return Registry.IsRegistered(ElementTypeName)
			&& Registry.GetDataTypeInfo(ElementTypeName, ElementInfo)
			&& FGraphBuilder::IsGraphMemberDataType(ElementInfo)
			&& FGraphBuilder::GetGraphMemberArrayTypeName(ElementTypeName) == DataTypeName;
	}

	TValueOrError<void, FString> CheckGraphMemberDataType(FName DataTypeName)
	{
		if (!CanGraphMemberUseDataType(DataTypeName))
		{
			return MakeError(FString::Printf(
				TEXT("'%s' is not a data type a graph member can use. Call GetGraphMemberDataTypes to list the names, and add ':Array' to one whose bHasArrayType is set"),
				*DataTypeName.ToString()));
		}
		return MakeValue();
	}

	TValueOrError<const FMetasoundFrontendClassVertex*, FString> FindGraphVertex(const UObject& MetaSound, const FMetaSoundFrontendDocumentBuilder& DocBuilder, EMetasoundFrontendClassType MemberType, FName MemberName)
	{
		const bool bIsInput = MemberType == EMetasoundFrontendClassType::Input;
		const FMetasoundFrontendClassVertex* Vertex = bIsInput
			? static_cast<const FMetasoundFrontendClassVertex*>(DocBuilder.FindGraphInput(MemberName))
			: static_cast<const FMetasoundFrontendClassVertex*>(DocBuilder.FindGraphOutput(MemberName));
		if (!Vertex)
		{
			return MakeError(FString::Printf(TEXT("'%s' has no graph %s '%s'"),
				*ToDisplayPath(&MetaSound), bIsInput ? TEXT("input") : TEXT("output"), *MemberName.ToString()));
		}
		return MakeValue(Vertex);
	}

	enum class EInterfaceMemberEdit : uint8
	{
		Refuse,
		Allow,
	};

	TValueOrError<const FMetasoundFrontendClassVertex*, FString> FindEditableGraphVertex(
		const UObject& MetaSound,
		const FMetaSoundFrontendDocumentBuilder& DocBuilder,
		EMetasoundFrontendClassType MemberType,
		FName MemberName,
		const TCHAR* FieldName,
		EInterfaceMemberEdit InterfaceMemberEdit)
	{
		TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found = FindGraphVertex(MetaSound, DocBuilder, MemberType, MemberName);
		if (Found.HasError() || InterfaceMemberEdit == EInterfaceMemberEdit::Allow)
		{
			return Found;
		}
		const FName InterfaceName = FindOwningInterface(DocBuilder.GetConstDocumentChecked(), *Found.GetValue(), MemberType);
		if (!InterfaceName.IsNone())
		{
			return MakeError(FString::Printf(TEXT("'%s' belongs to interface '%s', which sets its %s"), *MemberName.ToString(), *InterfaceName.ToString(), FieldName));
		}
		return Found;
	}

	bool HasSameSourceText(const FText& Text, const FText& OtherText)
	{
		return FTextInspector::GetSourceStringRef(Text).Equals(FTextInspector::GetSourceStringRef(OtherText), ESearchCase::CaseSensitive);
	}

	FText MakePackageLocalizedText(UObject& MetaSound, const FText& Text)
	{
		if (Text.IsEmpty())
		{
			return FText::GetEmpty();
		}
		const FString FullNamespace = TextNamespaceUtil::BuildFullNamespace(FString(), TextNamespaceUtil::EnsurePackageNamespace(&MetaSound), true);
		if (Text.ShouldGatherForLocalization() && FTextInspector::GetNamespace(Text).Get(FString()).Equals(FullNamespace, ESearchCase::CaseSensitive))
		{
			return Text;
		}
		return FText::AsLocalizable_Advanced(FullNamespace, FGuid::NewGuid().ToString(), FTextInspector::GetSourceStringRef(Text));
	}

	TArray<FText> MakePackageLocalizedTexts(UObject& MetaSound, TConstArrayView<FText> Texts)
	{
		TArray<FText> LocalizedTexts;
		LocalizedTexts.Reserve(Texts.Num());
		for (const FText& Text : Texts)
		{
			LocalizedTexts.Add(MakePackageLocalizedText(MetaSound, Text));
		}
		return LocalizedTexts;
	}

	FText GetMemberLabel(EMetasoundFrontendClassType MemberType)
	{
		return MemberType == EMetasoundFrontendClassType::Input ? LOCTEXT("InputLabel", "Input") : LOCTEXT("OutputLabel", "Output");
	}

	void RegisterWithViewSync(UObject& MetaSound)
	{
		Metasound::Frontend::FMetaSoundAssetRegistrationOptions Options = Metasound::Editor::FGraphBuilder::GetDefaultRegistrationOptions();
		Options.bForceViewSynchronization = true;
		Metasound::Editor::FGraphBuilder::RegisterGraphWithFrontend(MetaSound, MoveTemp(Options));
	}

	void RegisterAfterGraphEdit(UObject& MetaSound)
	{
		Metasound::Frontend::FMetaSoundAssetRegistrationOptions Options = Metasound::Editor::FGraphBuilder::GetDefaultRegistrationOptions();
		Options.bIgnoreIfLiveAuditioning = true;
		Metasound::Editor::FGraphBuilder::RegisterGraphWithFrontend(MetaSound, MoveTemp(Options));
	}

	void FinishGraphVertexEdit(UObject& MetaSound, const FGuid& MemberNodeID)
	{
		if (FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(&MetaSound))
		{
			AssetBase->GetModifyContext().AddMemberIDsModified({ MemberNodeID });
		}
		RegisterWithViewSync(MetaSound);
	}

	TValueOrError<void, FString> SetGraphVertexDisplayName(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, EMetasoundFrontendClassType MemberType, FName MemberName, const FText& DisplayName)
	{
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found =
			FindEditableGraphVertex(MetaSound, DocBuilder, MemberType, MemberName, TEXT("display name"), EInterfaceMemberEdit::Refuse);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (HasSameSourceText(Found.GetValue()->Metadata.GetDisplayName(), DisplayName))
		{
			return MakeValue();
		}

		const FGuid MemberNodeID = Found.GetValue()->NodeID;
		FText LocalizedDisplayName = MakePackageLocalizedText(MetaSound, DisplayName);
		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphMemberDisplayName", "Set MetaSound {0} '{1}' Display Name"),
			GetMemberLabel(MemberType), FText::FromName(MemberName)));
		MetaSound.Modify();
		if (MemberType == EMetasoundFrontendClassType::Input)
		{
			DocBuilder.SetGraphInputDisplayName(MemberName, MoveTemp(LocalizedDisplayName));
		}
		else
		{
			DocBuilder.SetGraphOutputDisplayName(MemberName, MoveTemp(LocalizedDisplayName));
		}
		FinishGraphVertexEdit(MetaSound, MemberNodeID);
		return MakeValue();
	}

	TValueOrError<void, FString> SetGraphVertexDescription(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, EMetasoundFrontendClassType MemberType, FName MemberName, const FText& Description)
	{
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found =
			FindEditableGraphVertex(MetaSound, DocBuilder, MemberType, MemberName, TEXT("description"), EInterfaceMemberEdit::Refuse);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (HasSameSourceText(Found.GetValue()->Metadata.GetDescription(), Description))
		{
			return MakeValue();
		}

		const FGuid MemberNodeID = Found.GetValue()->NodeID;
		FText LocalizedDescription = MakePackageLocalizedText(MetaSound, Description);
		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphMemberDescription", "Set MetaSound {0} '{1}' Description"),
			GetMemberLabel(MemberType), FText::FromName(MemberName)));
		MetaSound.Modify();
		if (MemberType == EMetasoundFrontendClassType::Input)
		{
			DocBuilder.SetGraphInputDescription(MemberName, MoveTemp(LocalizedDescription));
		}
		else
		{
			DocBuilder.SetGraphOutputDescription(MemberName, MoveTemp(LocalizedDescription));
		}
		FinishGraphVertexEdit(MetaSound, MemberNodeID);
		return MakeValue();
	}

	TValueOrError<void, FString> SetGraphVertexSortOrder(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, EMetasoundFrontendClassType MemberType, FName MemberName, int32 SortOrder)
	{
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found =
			FindEditableGraphVertex(MetaSound, DocBuilder, MemberType, MemberName, TEXT("sort order"), EInterfaceMemberEdit::Allow);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (Found.GetValue()->Metadata.SortOrderIndex == SortOrder)
		{
			return MakeValue();
		}

		const FGuid MemberNodeID = Found.GetValue()->NodeID;
		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphMemberSortOrder", "Set MetaSound {0} '{1}' Sort Order"),
			GetMemberLabel(MemberType), FText::FromName(MemberName)));
		MetaSound.Modify();
		if (MemberType == EMetasoundFrontendClassType::Input)
		{
			DocBuilder.SetGraphInputSortOrderIndex(MemberName, SortOrder);
		}
		else
		{
			DocBuilder.SetGraphOutputSortOrderIndex(MemberName, SortOrder);
		}
		FinishGraphVertexEdit(MetaSound, MemberNodeID);
		return MakeValue();
	}

	TValueOrError<void, FString> SetGraphVertexAdvancedDisplay(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, EMetasoundFrontendClassType MemberType, FName MemberName, bool bIsAdvancedDisplay)
	{
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found =
			FindEditableGraphVertex(MetaSound, DocBuilder, MemberType, MemberName, TEXT("advanced display"), EInterfaceMemberEdit::Refuse);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (Found.GetValue()->Metadata.bIsAdvancedDisplay == bIsAdvancedDisplay)
		{
			return MakeValue();
		}

		const FGuid MemberNodeID = Found.GetValue()->NodeID;
		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphMemberAdvancedDisplay", "Set MetaSound {0} '{1}' Advanced Display"),
			GetMemberLabel(MemberType), FText::FromName(MemberName)));
		MetaSound.Modify();
		if (MemberType == EMetasoundFrontendClassType::Input)
		{
			DocBuilder.SetGraphInputAdvancedDisplay(MemberName, bIsAdvancedDisplay);
		}
		else
		{
			DocBuilder.SetGraphOutputAdvancedDisplay(MemberName, bIsAdvancedDisplay);
		}
		FinishGraphVertexEdit(MetaSound, MemberNodeID);
		return MakeValue();
	}

	bool AreTextsEqual(TConstArrayView<FText> Texts, TConstArrayView<FText> OtherTexts)
	{
		if (Texts.Num() != OtherTexts.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < Texts.Num(); ++Index)
		{
			if (!HasSameSourceText(Texts[Index], OtherTexts[Index]))
			{
				return false;
			}
		}
		return true;
	}

	EMetasoundFrontendClassAccessFlags GetScriptAccessFlags()
	{
		EMetasoundFrontendClassAccessFlags ScriptFlags = EMetasoundFrontendClassAccessFlags::None;
		for (EMetasoundFrontendClassAccessFlags Flag : TEnumRange<EMetasoundFrontendClassAccessFlags>())
		{
			ScriptFlags |= Flag;
		}
		return ScriptFlags;
	}

	void EditAssetMetadata(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FText& TransactionName, TFunctionRef<void()> Edit)
	{
		const FScopedTransaction Transaction(TransactionName);
		MetaSound.Modify();
		Edit();
		DocBuilder.GetConstDocumentChecked().RootGraph.Style.UpdateChangeID();
		RegisterWithViewSync(MetaSound);
	}

	TValueOrError<void, FString> LayOutPage(UObject* MetaSound, FName PageName, Metasound::Editor::EGraphLayoutMode Mode, const FText& TransactionName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> Builder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (Builder.HasError())
		{
			return MakeError(Builder.StealError());
		}
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder.GetValue()->GetBuilder();
		TValueOrError<const FMetaSoundPageSettings*, FString> PageSettings = FindGraphPageSettings(DocBuilder, PageName);
		if (PageSettings.HasError())
		{
			return MakeError(PageSettings.StealError());
		}

		FAssetEditTransaction Transaction(*MetaSound, TransactionName);
		// Modify without dirtying, so a call that places nothing cancels cleanly: no undo entry, no unsaved change.
		constexpr bool bAlwaysMarkDirty = false;
		MetaSound->Modify(bAlwaysMarkDirty);
		// The editor graph exists only once the asset editor has opened the MetaSound.
		if (UEdGraph* EditorGraph = DocBuilder.GetMetasoundAsset().GetGraph())
		{
			EditorGraph->Modify(bAlwaysMarkDirty);
		}

		const TOptional<TArray<FGuid>> PositionedNodeIDs = Metasound::Editor::LayoutPage(DocBuilder, PageSettings.GetValue()->UniqueId, Mode);
		if (!PositionedNodeIDs.IsSet() || PositionedNodeIDs->IsEmpty())
		{
			Transaction.Cancel();
			return MakeValue();
		}

		MetaSound->MarkPackageDirty();
		// Location edits don't flag the document, so an open asset editor would otherwise not redraw.
		if (FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(MetaSound))
		{
			AssetBase->GetModifyContext().AddNodeIDsModified(TSet<FGuid>(*PositionedNodeIDs));
		}
		return MakeValue();
	}

	// A MetaSound page the caller may read or, for Write, edit.
	struct FPageAccess
	{
		UMetaSoundBuilderBase* Builder = nullptr;
		FGuid PageID;
	};

	TValueOrError<FPageAccess, FString> FindPage(UObject* MetaSound, FName PageName, EAssetAccess Access)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> Builder = FindAssetBuilder(MetaSound, Access);
		if (Builder.HasError())
		{
			return MakeError(Builder.StealError());
		}
		TValueOrError<const FMetaSoundPageSettings*, FString> PageSettings = FindGraphPageSettings(Builder.GetValue()->GetConstBuilder(), PageName);
		if (PageSettings.HasError())
		{
			return MakeError(PageSettings.StealError());
		}
		return MakeValue(FPageAccess { Builder.GetValue(), PageSettings.GetValue()->UniqueId });
	}

	constexpr int32 RefSuffixLengths[] = { 4, 8, 32 };
	constexpr int32 MaxRefsInError = 20;

	// Refs are echoed back by scripts, and nothing validates class or variable names.
	FString StripToAlphanumeric(const FString& Name)
	{
		FString Stripped;
		Stripped.Reserve(Name.Len());
		for (const TCHAR Char : Name)
		{
			if (FChar::IsAlnum(Char))
			{
				Stripped.AppendChar(Char);
			}
		}
		return Stripped;
	}

	// A variable node's class names its data type, not its variable, so the prefix names the variable.
	FString VariableRefPrefix(FName VariableName, EMetasoundFrontendClassType ClassType)
	{
		FString Variable = StripToAlphanumeric(VariableName.ToString());
		if (Variable.IsEmpty())
		{
			Variable = TEXT("Unnamed");
		}
		switch (ClassType)
		{
			case EMetasoundFrontendClassType::VariableMutator:
				return FString::Printf(TEXT("Variable.Set.%s"), *Variable);
			case EMetasoundFrontendClassType::VariableDeferredAccessor:
				return FString::Printf(TEXT("Variable.GetDelayed.%s"), *Variable);
			case EMetasoundFrontendClassType::VariableAccessor:
				return FString::Printf(TEXT("Variable.Get.%s"), *Variable);
			default:
				return FString::Printf(TEXT("Variable.%s"), *Variable);
		}
	}

	FString ClassRefPrefix(const FMetasoundFrontendClassName& ClassName)
	{
		FString Prefix = StripToAlphanumeric(ClassName.Name.ToString());
		return Prefix.IsEmpty() ? FString(TEXT("Node")) : Prefix;
	}

	bool IsMemberNodeType(EMetasoundFrontendClassType ClassType)
	{
		return ClassType == EMetasoundFrontendClassType::Input || ClassType == EMetasoundFrontendClassType::Output;
	}

	/**
	 * Script-facing refs for the nodes on one page. A ref is a name prefix plus the last 4 hex digits of the node ID.
	 * When two refs collide, the node with the higher ID gets 8 digits, then all 32. So adding or removing a node can
	 * change a colliding node's ref.
	 *
	 * Reads the document once on construction. Rebuild it after an edit that adds or removes nodes.
	 */
	class FNodeIndex
	{
	public:
		FNodeIndex(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID)
		{
			const FMetasoundFrontendGraph* Graph = DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraph(PageID);
			if (!Graph)
			{
				return;
			}

			// Ref collisions resolve in node ID order. RemoveNode swap-removes, so document order can change under a held ref.
			TArray<const FMetasoundFrontendNode*> SortedNodes;
			SortedNodes.Reserve(Graph->Nodes.Num());
			for (const FMetasoundFrontendNode& Node : Graph->Nodes)
			{
				SortedNodes.Add(&Node);
			}
			Algo::SortBy(SortedNodes, [](const FMetasoundFrontendNode* Node) { return Node->GetID(); });

			TArray<FString> Prefixes;
			Prefixes.Reserve(SortedNodes.Num());
			Nodes.Reserve(SortedNodes.Num());
			for (const FMetasoundFrontendNode* Node : SortedNodes)
			{
				FMetaSoundNodeInstance& Entry = Nodes.AddDefaulted_GetRef();
				Entry.NodeID = Node->GetID();
				if (!Node->Style.Display.Locations.IsEmpty())
				{
					Entry.Location = Node->Style.Display.Locations.CreateConstIterator()->Value;
					Entry.bHasLocation = true;
				}
				Entry.bUnconnectedPinsHidden = Node->Style.bUnconnectedPinsHidden;
				Entry.Comment = Node->Style.Display.Comment;
				Entry.bCommentVisible = Node->Style.Display.bCommentVisible;

				EMetasoundFrontendClassType ClassType = EMetasoundFrontendClassType::Invalid;
				if (const FMetasoundFrontendClass* Class = DocBuilder.FindDependency(Node->ClassID))
				{
					ClassType = Class->Metadata.GetType();
					Entry.ClassName = Class->Metadata.GetClassName();
					Entry.Version = Class->Metadata.GetVersion();
					Entry.bHasNewerVersion = Metasound::Editor::FGraphBuilder::FindUpgradeVersion(Class->Metadata).IsValid();
					// The accessor, not the field: native classes keep display text in transient metadata.
					Entry.DisplayName = Class->Metadata.GetDisplayName().ToString();
					if (FMetaSoundAssetKey::IsValidType(ClassType))
					{
						Entry.AssetPath = Metasound::Frontend::IMetaSoundAssetManager::GetChecked().FindAssetPath(FMetaSoundAssetKey(Class->Metadata)).ToString();
					}
				}

				if (IsMemberNodeType(ClassType))
				{
					Entry.MemberName = Node->Name;
					Prefixes.Emplace();
				}
				else if (const FMetasoundFrontendVariable* Variable = DocBuilder.FindGraphVariableByNodeID(Entry.NodeID, &PageID))
				{
					Entry.MemberName = Variable->Name;
					Prefixes.Add(VariableRefPrefix(Variable->Name, ClassType));
				}
				else
				{
					if (Entry.ClassName == Metasound::Frontend::FInputNodeTemplate::ClassName && Node->Interface.Inputs.Num() == 1)
					{
						const FMetasoundFrontendNode* InputNode = nullptr;
						DocBuilder.FindNodeOutputConnectedToNodeInput(Entry.NodeID, Node->Interface.Inputs[0].VertexID, &InputNode, &PageID);
						if (InputNode)
						{
							Entry.MemberName = InputNode->Name;
						}
					}
					Prefixes.Add(ClassRefPrefix(Entry.ClassName));
				}
			}

			// Member refs first, so a generated ref can't take a member's name. An input and an output can share a name.
			TSet<FString> TakenRefs;
			for (int32 Index = 0; Index < Nodes.Num(); ++Index)
			{
				if (!Prefixes[Index].IsEmpty())
				{
					continue;
				}
				FMetaSoundNodeInstance& Entry = Nodes[Index];
				FString MemberRef = Entry.MemberName.ToString();
				if (TakenRefs.Contains(MemberRef))
				{
					Prefixes[Index] = StripToAlphanumeric(MemberRef);
					continue;
				}
				Entry.Ref = MoveTemp(MemberRef);
				TakenRefs.Add(Entry.Ref);
			}
			for (int32 Index = 0; Index < Nodes.Num(); ++Index)
			{
				FMetaSoundNodeInstance& Entry = Nodes[Index];
				if (!Entry.Ref.IsEmpty())
				{
					continue;
				}
				const FString IDDigits = Entry.NodeID.ToString(EGuidFormats::Digits).ToLower();
				for (const int32 Length : RefSuffixLengths)
				{
					FString Candidate = FString::Printf(TEXT("%s_%s"), *Prefixes[Index], *IDDigits.Right(Length));
					if (!TakenRefs.Contains(Candidate))
					{
						Entry.Ref = MoveTemp(Candidate);
						break;
					}
				}
				// Only a page carrying the same node ID twice gets here.
				if (Entry.Ref.IsEmpty())
				{
					Entry.Ref = FString::Printf(TEXT("%s_%s_%d"), *Prefixes[Index], *IDDigits, Index);
				}
				TakenRefs.Add(Entry.Ref);
			}

			Algo::SortBy(Nodes, &FMetaSoundNodeInstance::Ref);
			NodeIndexByID.Reserve(Nodes.Num());
			NodeIndexByRef.Reserve(Nodes.Num());
			for (int32 Index = 0; Index < Nodes.Num(); ++Index)
			{
				NodeIndexByID.Add(Nodes[Index].NodeID, Index);
				NodeIndexByRef.Add(Nodes[Index].Ref, Index);
			}
		}

		/** Nodes on the page, sorted by Ref. Empty when the document has no graph for the page. */
		TConstArrayView<FMetaSoundNodeInstance> GetNodes() const
		{
			return Nodes;
		}

		/** Null when the page has no node with that ID. */
		const FMetaSoundNodeInstance* FindNode(const FGuid& NodeID) const
		{
			const int32* Index = NodeIndexByID.Find(NodeID);
			return Index ? &Nodes[*Index] : nullptr;
		}

		/** Node a ref, node ID or graph member name names. */
		TValueOrError<const FMetaSoundNodeInstance*, FString> ResolveNode(const FString& Token) const
		{
			if (const int32* Index = NodeIndexByRef.Find(Token))
			{
				return MakeValue(&Nodes[*Index]);
			}
			FGuid NodeID;
			if (FGuid::Parse(Token, NodeID))
			{
				if (const FMetaSoundNodeInstance* Node = FindNode(NodeID))
				{
					return MakeValue(Node);
				}
			}

			if (Token.IsEmpty())
			{
				return MakeError(TEXT("No node given. Pass a Ref or NodeID from GetNodes, or a graph input or output name"));
			}
			const int32 ShownCount = FMath::Min(Nodes.Num(), MaxRefsInError);
			FString Shown = FString::JoinBy(TConstArrayView<FMetaSoundNodeInstance>(Nodes.GetData(), ShownCount), TEXT(", "),
				[](const FMetaSoundNodeInstance& Node) { return Node.Ref; });
			if (Nodes.Num() > ShownCount)
			{
				Shown += FString::Printf(TEXT(" and %d more"), Nodes.Num() - ShownCount);
			}
			return MakeError(FString::Printf(TEXT("No node '%s' on this page. Nodes: %s"), *Token, Shown.IsEmpty() ? TEXT("(none)") : *Shown));
		}

		/** Ref of the node with NodeID, or the ID itself when the page has no such node. */
		FString GetRefOrID(const FGuid& NodeID) const
		{
			const FMetaSoundNodeInstance* Node = FindNode(NodeID);
			return Node ? Node->Ref : NodeID.ToString(EGuidFormats::DigitsWithHyphens);
		}

	private:
		TArray<FMetaSoundNodeInstance> Nodes;
		TMap<FGuid, int32> NodeIndexByID;
		TMap<FString, int32> NodeIndexByRef;
	};

	FMetaSoundGraphEdge MakeGraphEdge(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FNodeIndex& Index, const FGuid& PageID, const FMetasoundFrontendEdge& FrontendEdge)
	{
		FMetaSoundGraphEdge Edge;
		Edge.FromNode = Index.GetRefOrID(FrontendEdge.FromNodeID);
		Edge.ToNode = Index.GetRefOrID(FrontendEdge.ToNodeID);
		TArray<FString> Problems;
		if (!Index.FindNode(FrontendEdge.FromNodeID))
		{
			Problems.Add(FString::Printf(TEXT("the page has no node %s"), *Edge.FromNode));
		}
		else if (const FMetasoundFrontendVertex* Output = DocBuilder.FindNodeOutput(FrontendEdge.FromNodeID, FrontendEdge.FromVertexID, &PageID))
		{
			Edge.FromPin = Output->Name;
		}
		else
		{
			Problems.Add(FString::Printf(TEXT("'%s' has no output with vertex ID %s"), *Edge.FromNode, *FrontendEdge.FromVertexID.ToString(EGuidFormats::DigitsWithHyphens)));
		}
		if (!Index.FindNode(FrontendEdge.ToNodeID))
		{
			Problems.Add(FString::Printf(TEXT("the page has no node %s"), *Edge.ToNode));
		}
		else if (const FMetasoundFrontendVertex* Input = DocBuilder.FindNodeInput(FrontendEdge.ToNodeID, FrontendEdge.ToVertexID, &PageID))
		{
			Edge.ToPin = Input->Name;
		}
		else
		{
			Problems.Add(FString::Printf(TEXT("'%s' has no input with vertex ID %s"), *Edge.ToNode, *FrontendEdge.ToVertexID.ToString(EGuidFormats::DigitsWithHyphens)));
		}
		Edge.Problem = FString::Join(Problems, TEXT("; "));
		return Edge;
	}

	// Pins the editor draws, in drawing order. The rest, such as a variable node's stack pins, aren't user-editable.
	TArray<const FMetasoundFrontendVertex*> GetDisplayOrderPins(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetasoundFrontendNode& Node, const FGuid& PageID, EEdGraphPinDirection Direction)
	{
		TArray<const FMetasoundFrontendVertex*> Inputs;
		TArray<const FMetasoundFrontendVertex*> Outputs;
		Metasound::Editor::GetNodeVerticesInDisplayOrder(DocBuilder, Node, DocBuilder.FindDependency(Node.ClassID), PageID, Inputs, Outputs);
		const FGuid& NodeID = Node.GetID();
		if (Direction == EGPD_Input)
		{
			Inputs.RemoveAll([&DocBuilder, &NodeID, &PageID](const FMetasoundFrontendVertex* Vertex) { return !DocBuilder.IsNodeInputConnectionUserModifiable(NodeID, Vertex->VertexID, &PageID); });
			return Inputs;
		}
		Outputs.RemoveAll([&DocBuilder, &NodeID, &PageID](const FMetasoundFrontendVertex* Vertex) { return !DocBuilder.IsNodeOutputConnectionUserModifiable(NodeID, Vertex->VertexID, &PageID); });
		return Outputs;
	}

	TValueOrError<const FMetasoundFrontendVertex*, FString> FindPin(const TCHAR* ArgumentName, const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetaSoundNodeInstance& Node, const FGuid& PageID, FName PinName, EEdGraphPinDirection Direction)
	{
		const FMetasoundFrontendNode* FrontendNode = DocBuilder.FindNode(Node.NodeID, &PageID);
		check(FrontendNode);
		const TArray<const FMetasoundFrontendVertex*> Pins = GetDisplayOrderPins(DocBuilder, *FrontendNode, PageID, Direction);
		if (!PinName.IsNone())
		{
			if (const FMetasoundFrontendVertex* const* Pin = Pins.FindByPredicate([PinName](const FMetasoundFrontendVertex* Vertex) { return Vertex->Name == PinName; }))
			{
				return MakeValue(*Pin);
			}
		}

		const FString PinList = Pins.IsEmpty()
			? FString(TEXT("(none)"))
			: FString::JoinBy(Pins, TEXT(", "), [](const FMetasoundFrontendVertex* Vertex) { return FString::Printf(TEXT("'%s' (%s)"), *Vertex->Name.ToString(), *Vertex->TypeName.ToString()); });
		const FString DirectionName = LexToString(Direction);
		const FString Problem = PinName.IsNone()
			? FString::Printf(TEXT("%s can't be empty. Name a pin of '%s'"), ArgumentName, *Node.Ref)
			: FString::Printf(TEXT("'%s' has no %s '%s'"), *Node.Ref, *DirectionName.ToLower(), *PinName.ToString());
		return MakeError(FString::Printf(TEXT("%s. %ss: %s"), *Problem, *DirectionName, *PinList));
	}

	const FMetasoundFrontendLiteral* FindStoredInputValue(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& NodeID, const FMetasoundFrontendVertex& Input, const FGuid& PageID)
	{
		if (!Metasound::Editor::CanDataTypeHaveDefault(Input.TypeName))
		{
			return nullptr;
		}
		const FMetasoundFrontendVertexLiteral* Literal = DocBuilder.FindNodeInputDefault(NodeID, Input.VertexID, &PageID);
		return Literal && Literal->Value.GetType() != EMetasoundFrontendLiteralType::None ? &Literal->Value : nullptr;
	}

	FMetaSoundNodeInstancePin MakePin(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetasoundFrontendNode& Node, const FMetasoundFrontendVertex& Vertex, const FGuid& PageID, EEdGraphPinDirection Direction)
	{
		FMetaSoundNodeInstancePin Pin;
		Pin.Name = Vertex.Name;
		Pin.DataType = Vertex.TypeName;
		// Access type is a class fact. The node's own interface carries only name and type.
		if (const FMetasoundFrontendClass* Class = DocBuilder.FindDependency(Node.ClassID))
		{
			const FMetasoundFrontendClassInterface& ClassInterface = Class->GetInterfaceForNode(Node);
			auto IsPin = [&Vertex](const FMetasoundFrontendClassVertex& ClassVertex) { return ClassVertex.Name == Vertex.Name; };
			const FMetasoundFrontendClassVertex* ClassVertex = Direction == EGPD_Input
				? static_cast<const FMetasoundFrontendClassVertex*>(ClassInterface.Inputs.FindByPredicate(IsPin))
				: static_cast<const FMetasoundFrontendClassVertex*>(ClassInterface.Outputs.FindByPredicate(IsPin));
			Pin.bIsConstructor = ClassVertex && ClassVertex->AccessType == EMetasoundFrontendVertexAccessType::Value;
		}
		if (Direction == EGPD_Input)
		{
			if (const FMetasoundFrontendLiteral* Literal = FindStoredInputValue(DocBuilder, Node.GetID(), Vertex, PageID))
			{
				Pin.Value = Metasound::Editor::FormatLiteralValue(*Literal);
				Pin.bHasValue = true;
			}
			Pin.bIsConnected = DocBuilder.IsNodeInputConnected(Node.GetID(), Vertex.VertexID, &PageID);
		}
		else
		{
			Pin.bIsConnected = DocBuilder.IsNodeOutputConnected(Node.GetID(), Vertex.VertexID, &PageID);
		}
		return Pin;
	}

	bool IsGraphInputNode(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, const FGuid& NodeID)
	{
		const FMetasoundFrontendNode* Node = DocBuilder.FindNode(NodeID, &PageID);
		const FMetasoundFrontendClass* Class = Node ? DocBuilder.FindDependency(Node->ClassID) : nullptr;
		return Class && Class->Metadata.GetType() == EMetasoundFrontendClassType::Input;
	}

	TValueOrError<const FMetaSoundNodeInstance*, FString> ResolveCommentableNode(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, const FNodeIndex& Index, const FString& Node)
	{
		TValueOrError<const FMetaSoundNodeInstance*, FString> ResolvedNode = Index.ResolveNode(Node);
		if (ResolvedNode.HasError())
		{
			return ResolvedNode;
		}
		const FMetaSoundNodeInstance* Resolved = ResolvedNode.GetValue();
		if (IsGraphInputNode(DocBuilder, PageID, Resolved->NodeID))
		{
			return MakeError(FString::Printf(TEXT("'%s' is the node of graph input '%s', which the editor doesn't draw. Call AddGraphInputNode and comment the node it returns"),
				*Resolved->Ref, *Resolved->MemberName.ToString()));
		}
		return MakeValue(Resolved);
	}

	TValueOrError<FGuid, FString> FindCanvasLocationKey(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, FName PageName, const FMetaSoundNodeInstance& Node)
	{
		const FMetasoundFrontendNode* FrontendNode = DocBuilder.FindNode(Node.NodeID, &PageID);
		check(FrontendNode);
		const FMetasoundFrontendClass* Class = DocBuilder.FindDependency(FrontendNode->ClassID);
		const EMetasoundFrontendClassType ClassType = Class ? Class->Metadata.GetType() : EMetasoundFrontendClassType::Invalid;
		if (ClassType == EMetasoundFrontendClassType::Input)
		{
			return MakeError(FString::Printf(TEXT("'%s' is the node of graph input '%s', which the editor doesn't draw. Move its canvas input node instead. GetNodes lists those with MemberName '%s'"),
				*Node.Ref, *Node.MemberName.ToString(), *Node.MemberName.ToString()));
		}
		if (!FrontendNode->Style.Display.Locations.IsEmpty())
		{
			return MakeValue(FrontendNode->Style.Display.Locations.CreateConstIterator()->Key);
		}
		if (ClassType == EMetasoundFrontendClassType::Output)
		{
			return MakeError(FString::Printf(TEXT("Graph output '%s' has no location on page '%s'. Call AddGraphOutputNode first"),
				*Node.MemberName.ToString(), *PageName.ToString()));
		}
		return MakeError(FString::Printf(TEXT("'%s' has no location on page '%s', so the editor doesn't draw it. Call PlaceUnplacedNodes first"),
			*Node.Ref, *PageName.ToString()));
	}

	TValueOrError<void, FString> CheckCanvasLocation(const FVector2D& Location)
	{
		if (!FMath::IsFinite(Location.X) || !FMath::IsFinite(Location.Y))
		{
			return MakeError(FString::Printf(TEXT("Location (%s) must be finite"), *Location.ToString()));
		}
		constexpr double Lowest = TNumericLimits<int32>::Lowest();
		constexpr double Highest = TNumericLimits<int32>::Max();
		if (Location.X < Lowest || Location.X > Highest || Location.Y < Lowest || Location.Y > Highest)
		{
			return MakeError(FString::Printf(TEXT("Location (%s) is off the canvas. X and Y must be within int32, %d to %d"),
				*Location.ToString(), TNumericLimits<int32>::Lowest(), TNumericLimits<int32>::Max()));
		}
		return MakeValue();
	}

	void MarkNodesModified(UObject& MetaSound, const TSet<FGuid>& NodeIDs)
	{
		if (FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(&MetaSound))
		{
			AssetBase->GetModifyContext().AddNodeIDsModified(NodeIDs);
		}
	}

	void FinishNodeEdit(UObject& MetaSound, const TSet<FGuid>& NodeIDs)
	{
		MarkNodesModified(MetaSound, NodeIDs);
		RegisterAfterGraphEdit(MetaSound);
	}

	void AddNeighbourNodeIDs(const FMetasoundFrontendGraph& Graph, TSet<FGuid>& InOutNodeIDs)
	{
		TArray<FGuid> Neighbours;
		for (const FMetasoundFrontendEdge& Edge : Graph.Edges)
		{
			if (InOutNodeIDs.Contains(Edge.FromNodeID))
			{
				Neighbours.Add(Edge.ToNodeID);
			}
			else if (InOutNodeIDs.Contains(Edge.ToNodeID))
			{
				Neighbours.Add(Edge.FromNodeID);
			}
		}
		InOutNodeIDs.Append(MoveTemp(Neighbours));
	}

	void MarkDocumentModified(UObject& MetaSound)
	{
		if (FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(&MetaSound))
		{
			AssetBase->GetModifyContext().SetDocumentModified();
		}
	}

	FMetaSoundGraphComment MakeGraphComment(const FGuid& CommentID, const FMetaSoundFrontendGraphComment& Comment)
	{
		FMetaSoundGraphComment Entry;
		Entry.CommentID = CommentID;
		Entry.Text = Comment.Comment;
		Entry.Position = FVector2D(Comment.Position.X, Comment.Position.Y);
		Entry.Size = FVector2D(Comment.Size.X, Comment.Size.Y);
		Entry.Color = Comment.Color;
		Entry.FontSize = Comment.FontSize;
		Entry.bGroupMovement = Comment.MoveMode == EMetaSoundFrontendGraphCommentMoveMode::GroupMovement;
		Entry.bColorBubble = Comment.bColorBubble;
		return Entry;
	}

	FIntVector2 RoundToCanvasUnits(const FVector2D& Value)
	{
		return FIntVector2(FMath::RoundToInt32(Value.X), FMath::RoundToInt32(Value.Y));
	}

	constexpr int32 MinCommentSize = 30;

	TValueOrError<void, FString> CheckCommentSize(const FVector2D& Size)
	{
		const FIntVector2 Rounded = RoundToCanvasUnits(Size);
		if (Rounded.X < MinCommentSize || Rounded.Y < MinCommentSize)
		{
			return MakeError(FString::Printf(TEXT("Size (%s) must be at least %d in both axes, the smallest box the canvas allows"), *Size.ToString(), MinCommentSize));
		}
		return MakeValue();
	}

	TValueOrError<FMetaSoundFrontendGraphComment*, FString> FindGraphComment(FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, FName PageName, const FGuid& CommentID)
	{
		if (FMetaSoundFrontendGraphComment* Comment = DocBuilder.FindGraphComment(CommentID, &PageID))
		{
			return MakeValue(Comment);
		}
		return MakeError(FString::Printf(TEXT("Page '%s' has no comment box '%s'. GetGraphComments lists them"), *PageName.ToString(), *CommentID.ToString()));
	}

	TValueOrError<void, FString> EditGraphComment(UObject& MetaSound, const FPageAccess& Page, FName PageName, const FGuid& CommentID, const FText& TransactionName,
		TFunctionRef<bool(const FMetaSoundFrontendGraphComment&)> HasValue, TFunctionRef<void(FMetaSoundFrontendGraphComment&)> Edit)
	{
		const TValueOrError<FMetaSoundFrontendGraphComment*, FString> Found = FindGraphComment(Page.Builder->GetBuilder(), Page.PageID, PageName, CommentID);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (HasValue(*Found.GetValue()))
		{
			return MakeValue();
		}

		const FScopedTransaction Transaction(TransactionName);
		MetaSound.Modify();
		Edit(*Found.GetValue());
		MarkDocumentModified(MetaSound);
		return MakeValue();
	}

	// True when ClassMetadata names MetaSound's own asset or an asset that references it.
	bool AddingClassCausesLoop(const UObject& MetaSound, const FMetasoundFrontendClassMetadata& ClassMetadata)
	{
		using namespace Metasound::Frontend;

		if (!FMetaSoundAssetKey::IsValidType(ClassMetadata.GetType()))
		{
			return false;
		}
		const IMetaSoundAssetManager& AssetManager = IMetaSoundAssetManager::GetChecked();
		const FMetasoundAssetBase* Parent = AssetManager.GetAsAsset(MetaSound);
		if (!Parent)
		{
			return false;
		}
		// Class names catch a self-reference on an asset the asset manager doesn't track yet.
		const FMetaSoundAssetKey ChildKey(ClassMetadata);
		if (ChildKey.ClassName == Parent->GetConstDocumentChecked().RootGraph.Metadata.GetClassName())
		{
			return true;
		}
		const FMetasoundAssetBase* Child = AssetManager.FindAssetPath(ChildKey).IsValid() ? AssetManager.TryLoadAssetFromKey(ChildKey) : nullptr;
		return Child && Parent->AddingReferenceCausesLoop(*Child);
	}

	FMetaSoundNodeInstance PlaceAddedNode(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, FGuid NewNodeID)
	{
		Metasound::Editor::PlaceNodes(DocBuilder, PageID, { NewNodeID });
		FinishNodeEdit(MetaSound, { NewNodeID });

		const FNodeIndex Index(DocBuilder, PageID);
		const FMetaSoundNodeInstance* Added = Index.FindNode(NewNodeID);
		check(Added);
		return *Added;
	}

	TValueOrError<const FMetasoundFrontendNode*, FString> FindPageGraphOutputNode(
		const UObject& MetaSound,
		const FMetaSoundFrontendDocumentBuilder& DocBuilder,
		const FGuid& PageID,
		FName PageName,
		FName OutputName)
	{
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found = FindGraphVertex(MetaSound, DocBuilder, EMetasoundFrontendClassType::Output, OutputName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (const FMetasoundFrontendNode* OutputNode = DocBuilder.FindGraphOutputNode(OutputName, &PageID))
		{
			return MakeValue(OutputNode);
		}
		return MakeError(FString::Printf(TEXT("Page '%s' has no node for graph output '%s'"), *PageName.ToString(), *OutputName.ToString()));
	}

	TValueOrError<FMetaSoundNodeInstance, FString> PlaceGraphOutputNode(
		UObject& MetaSound,
		FMetaSoundFrontendDocumentBuilder& DocBuilder,
		const FGuid& PageID,
		FName PageName,
		FName OutputName)
	{
		const TValueOrError<const FMetasoundFrontendNode*, FString> Found = FindPageGraphOutputNode(MetaSound, DocBuilder, PageID, PageName, OutputName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetasoundFrontendNode& OutputNode = *Found.GetValue();
		const FGuid NodeID = OutputNode.GetID();
		if (!OutputNode.Style.Display.Locations.IsEmpty())
		{
			return MakeError(FString::Printf(TEXT("Graph output '%s' has a node on page '%s' already. An output has one node per page"),
				*OutputName.ToString(), *PageName.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("AddGraphOutputNode", "Add MetaSound Graph Output Node '{0}'"), FText::FromName(OutputName)));
		MetaSound.Modify();
		return MakeValue(PlaceAddedNode(MetaSound, DocBuilder, PageID, NodeID));
	}

	TValueOrError<void, FString> UnplaceGraphOutputNode(
		UObject& MetaSound,
		FMetaSoundFrontendDocumentBuilder& DocBuilder,
		const FGuid& PageID,
		FName PageName,
		FName OutputName)
	{
		const TValueOrError<const FMetasoundFrontendNode*, FString> Found = FindPageGraphOutputNode(MetaSound, DocBuilder, PageID, PageName, OutputName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetasoundFrontendNode& OutputNode = *Found.GetValue();
		const FMetasoundFrontendDocument& Document = DocBuilder.GetConstDocumentChecked();
		const FMetasoundFrontendClassOutput* Output = DocBuilder.FindGraphOutput(OutputName);
		check(Output);
		FMetasoundFrontendInterface Interface;
		FText RequiredText;
		const FName InterfaceName = FindOwningInterface(Document, *Output, EMetasoundFrontendClassType::Output, &Interface);
		if (!InterfaceName.IsNone() && Interface.IsMemberOutputRequired(OutputName, RequiredText))
		{
			return MakeError(FString::Printf(TEXT("Interface '%s' requires graph output '%s' on the canvas: %s"),
				*InterfaceName.ToString(), *OutputName.ToString(), *RequiredText.ToString()));
		}
		if (OutputNode.Style.Display.Locations.IsEmpty())
		{
			return MakeError(FString::Printf(TEXT("Graph output '%s' has no node on page '%s'. Call AddGraphOutputNode to add it"),
				*OutputName.ToString(), *PageName.ToString()));
		}

		const FGuid NodeID = OutputNode.GetID();
		TSet<FGuid> ModifiedNodeIDs = { NodeID };
		AddNeighbourNodeIDs(Document.RootGraph.FindConstGraphChecked(PageID), ModifiedNodeIDs);
		const FScopedTransaction Transaction(FText::Format(LOCTEXT("RemoveGraphOutputNode", "Remove MetaSound Graph Output Node '{0}'"), FText::FromName(OutputName)));
		MetaSound.Modify();
		DocBuilder.RemoveEdges(NodeID, &PageID);
		DocBuilder.RemoveNodeLocation(NodeID, nullptr, &PageID);
		FinishNodeEdit(MetaSound, ModifiedNodeIDs);
		return MakeValue();
	}

	TValueOrError<const FMetasoundFrontendVariable*, FString> FindVariable(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, FName PageName, FName VariableName)
	{
		if (const FMetasoundFrontendVariable* Variable = DocBuilder.FindGraphVariable(VariableName, &PageID))
		{
			return MakeValue(Variable);
		}
		const FMetasoundFrontendGraph& Graph = DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(PageID);
		const FString Variables = Graph.Variables.IsEmpty()
			? FString(TEXT("(none)"))
			: FString::JoinBy(Graph.Variables, TEXT(", "), [](const FMetasoundFrontendVariable& Candidate) { return Candidate.Name.ToString(); });
		return MakeError(FString::Printf(TEXT("Page '%s' has no variable '%s'. Variables: %s"), *PageName.ToString(), *VariableName.ToString(), *Variables));
	}

	template <typename EnumType>
	using TScriptEnumNames = TConstArrayView<TPair<FName, EnumType>>;

	TScriptEnumNames<EMetasoundMemberDefaultWidget> GetFloatWidgetNames()
	{
		static const TPair<FName, EMetasoundMemberDefaultWidget> Names[] =
		{
			{ FName("None"), EMetasoundMemberDefaultWidget::None },
			{ FName("Slider"), EMetasoundMemberDefaultWidget::Slider },
			{ FName("Knob"), EMetasoundMemberDefaultWidget::RadialSlider },
		};
		return Names;
	}

	TScriptEnumNames<EAudioUnitsValueType> GetFloatWidgetUnitNames()
	{
		static const TPair<FName, EAudioUnitsValueType> Names[] =
		{
			{ FName("Linear"), EAudioUnitsValueType::Linear },
			{ FName("Frequency"), EAudioUnitsValueType::Frequency },
			{ FName("Volume"), EAudioUnitsValueType::Volume },
		};
		return Names;
	}

	TScriptEnumNames<EMetasoundBoolMemberDefaultWidget> GetBoolWidgetNames()
	{
		static const TPair<FName, EMetasoundBoolMemberDefaultWidget> Names[] =
		{
			{ FName("None"), EMetasoundBoolMemberDefaultWidget::None },
			{ FName("Button"), EMetasoundBoolMemberDefaultWidget::Button },
		};
		return Names;
	}

	template <typename EnumType>
	FName FindScriptEnumName(TScriptEnumNames<EnumType> Names, EnumType Value)
	{
		const TPair<FName, EnumType>* Found = Names.FindByPredicate([Value](const TPair<FName, EnumType>& Entry) { return Entry.Value == Value; });
		return Found ? Found->Key : NAME_None;
	}

	template <typename EnumType>
	TValueOrError<EnumType, FString> FindScriptEnumValue(TScriptEnumNames<EnumType> Names, FName Name, const TCHAR* FieldName, const TCHAR* ListFunctionName)
	{
		if (const TPair<FName, EnumType>* Found = Names.FindByPredicate([Name](const TPair<FName, EnumType>& Entry) { return Entry.Key == Name; }))
		{
			return MakeValue(Found->Value);
		}
		return MakeError(FString::Printf(TEXT("'%s' is not a %s. Use one of: %s. %s lists them"), *Name.ToString(), FieldName,
			*FString::JoinBy(Names, TEXT(", "), [](const TPair<FName, EnumType>& Entry) { return Entry.Key.ToString(); }), ListFunctionName));
	}

	template <typename EnumType>
	TArray<FName> ListScriptEnumNames(TScriptEnumNames<EnumType> Names)
	{
		TArray<FName> List;
		Algo::Transform(Names, List, [](const TPair<FName, EnumType>& Entry) { return Entry.Key; });
		return List;
	}

	enum class EMemberSettingsKind : uint8
	{
		None,
		Float,
		Bool,
	};

	EMemberSettingsKind FindMemberSettingsKind(FName DataType)
	{
		if (DataType == Metasound::GetMetasoundDataTypeName<Metasound::FTrigger>())
		{
			return EMemberSettingsKind::None;
		}
		const TSubclassOf<UMetasoundEditorGraphMemberDefaultLiteral> LiteralClass = UMetaSoundEditorSubsystem::GetConstChecked().GetLiteralClassForType(DataType);
		if (LiteralClass && LiteralClass->IsChildOf(UMetasoundEditorGraphMemberDefaultFloat::StaticClass()))
		{
			return EMemberSettingsKind::Float;
		}
		if (LiteralClass && LiteralClass->IsChildOf(UMetasoundEditorGraphMemberDefaultBool::StaticClass()))
		{
			return EMemberSettingsKind::Bool;
		}
		return EMemberSettingsKind::None;
	}

	TArray<FName> ListInputWidgetNames(FName DataType)
	{
		switch (FindMemberSettingsKind(DataType))
		{
			case EMemberSettingsKind::Float:
			{
				return ListScriptEnumNames(GetFloatWidgetNames());
			}
			case EMemberSettingsKind::Bool:
			{
				return ListScriptEnumNames(GetBoolWidgetNames());
			}
			default:
			{
				return { };
			}
		}
	}

	struct FMetadataInput
	{
		FGuid MemberID;
		FName Name;
		FName DataType;
	};

	TValueOrError<FMetadataInput, FString> FindMetadataInput(const UObject& MetaSound, const FMetaSoundFrontendDocumentBuilder& DocBuilder, FName InputName)
	{
		if (const FMetasoundFrontendClassInput* Input = DocBuilder.FindGraphInput(InputName))
		{
			return MakeValue(FMetadataInput{ Input->NodeID, Input->Name, Input->TypeName });
		}
		return MakeError(FString::Printf(TEXT("'%s' has no graph input '%s'"), *ToDisplayPath(&MetaSound), *InputName.ToString()));
	}

	TValueOrError<void, FString> CheckMemberSettingsKind(const FMetadataInput& Input, EMemberSettingsKind Kind)
	{
		if (FindMemberSettingsKind(Input.DataType) != Kind)
		{
			if (Kind == EMemberSettingsKind::Bool && Input.DataType == Metasound::GetMetasoundDataTypeName<Metasound::FTrigger>())
			{
				return MakeError(FString::Printf(TEXT("'%s' is a Trigger input, and triggers have no widget"), *Input.Name.ToString()));
			}
			return MakeError(FString::Printf(TEXT("'%s' is a %s input, and its default isn't a %s"), *Input.Name.ToString(), *Input.DataType.ToString(),
				Kind == EMemberSettingsKind::Float ? TEXT("float") : TEXT("bool")));
		}
		return MakeValue();
	}

	template <typename LiteralType>
	LiteralType* FindMemberLiteral(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input)
	{
		const TSubclassOf<UMetasoundEditorGraphMemberDefaultLiteral> LiteralClass = UMetaSoundEditorSubsystem::GetConstChecked().GetLiteralClassForType(Input.DataType);
		UMetaSoundFrontendMemberMetadata* Existing = DocBuilder.FindMemberMetadata(Input.MemberID);
		return Existing && LiteralClass && Existing->IsA(LiteralClass) ? Cast<LiteralType>(Existing) : nullptr;
	}

	template <typename LiteralType>
	void EditMemberLiteral(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input, TFunctionRef<void(LiteralType&)> Edit)
	{
		if (LiteralType* Existing = FindMemberLiteral<LiteralType>(DocBuilder, Input))
		{
			Existing->Modify();
			Edit(*Existing);
			return;
		}
		const TSubclassOf<UMetasoundEditorGraphMemberDefaultLiteral> LiteralClass = UMetaSoundEditorSubsystem::GetConstChecked().GetLiteralClassForType(Input.DataType);
		LiteralType* NewLiteral = CastChecked<LiteralType>(NewObject<UMetasoundEditorGraphMemberDefaultLiteral>(&MetaSound, LiteralClass, NAME_None, RF_Transactional));
		NewLiteral->MemberID = Input.MemberID;
		NewLiteral->Initialize();
		Edit(*NewLiteral);
		DocBuilder.SetMemberMetadata(*NewLiteral);
	}

	bool AreRangesNearlyEqual(const FVector2D& Range, const FVector2D& OtherRange)
	{
		const auto IsNearlyEqual = [](double Value, double OtherValue)
		{
			return FMath::Abs(Value - OtherValue) <= 1.e-5 * FMath::Max3(1.0, FMath::Abs(Value), FMath::Abs(OtherValue));
		};
		return IsNearlyEqual(Range.X, OtherRange.X) && IsNearlyEqual(Range.Y, OtherRange.Y);
	}

	FVector2D ApplyEditorRange(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input, const FVector2D& Range)
	{
		const FMetasoundFrontendClassInput* ClassInput = DocBuilder.FindGraphInput(Input.Name);
		const FMetasoundFrontendLiteral* Default = ClassInput ? ClassInput->FindConstDefault(Metasound::Frontend::DefaultPageID) : nullptr;
		if (!Default)
		{
			return Range;
		}
		const TSubclassOf<UMetasoundEditorGraphMemberDefaultLiteral> LiteralClass = UMetaSoundEditorSubsystem::GetConstChecked().GetLiteralClassForType(Input.DataType);
		UMetasoundEditorGraphMemberDefaultFloat* Preview = CastChecked<UMetasoundEditorGraphMemberDefaultFloat>(
			NewObject<UMetasoundEditorGraphMemberDefaultLiteral>(GetTransientPackage(), LiteralClass));
		Preview->Range = Range;
		Preview->SetFromLiteral(*Default, Metasound::Frontend::DefaultPageID);
		return Preview->GetRange();
	}

	float ConvertVolumeWidgetDecibelsToLinear(float Decibels)
	{
		return Decibels <= SAudioVolumeRadialSlider::MinDbValue ? 0.0f : ::Audio::ConvertToLinear(Decibels);
	}

	void FinishMemberMetadataEdit(UObject& MetaSound, const FGuid& MemberID)
	{
		if (FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(&MetaSound))
		{
			FMetasoundFrontendDocumentModifyContext& ModifyContext = AssetBase->GetModifyContext();
			ModifyContext.AddMemberIDsModified({ MemberID });
			if (const UMetasoundEditorGraph* EditorGraph = Cast<UMetasoundEditorGraph>(AssetBase->GetGraph()))
			{
				if (const UMetasoundEditorGraphMember* EditorMember = EditorGraph->FindMember(MemberID))
				{
					TSet<FGuid> NodeIDs;
					Algo::Transform(EditorMember->GetNodes(), NodeIDs, [](const UMetasoundEditorGraphMemberNode* Node) { return Node->GetNodeID(); });
					ModifyContext.AddNodeIDsModified(NodeIDs);
				}
			}
		}
		RegisterWithViewSync(MetaSound);
	}

	FMetaSoundFloatSettings MakeFloatSettings(const UMetasoundEditorGraphMemberDefaultFloat& Literal)
	{
		FMetaSoundFloatSettings Settings;
		Settings.bClampDefault = Literal.ClampDefault;
		Settings.Range = Literal.GetRange();
		Settings.Widget = FindScriptEnumName(GetFloatWidgetNames(), Literal.WidgetType);
		Settings.WidgetOrientation = Literal.WidgetOrientation;
		Settings.WidgetUnit = FindScriptEnumName(GetFloatWidgetUnitNames(), Literal.WidgetUnitValueType);
		Settings.bVolumeOutputLinear = Literal.VolumeWidgetUseLinearOutput;
		Settings.VolumeDecibelRange = Literal.VolumeWidgetDecibelRange;
		return Settings;
	}

	FMetaSoundFloatSettings GetFloatSettings(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input)
	{
		FMetaSoundFloatSettings Settings;
		if (const UMetasoundEditorGraphMemberDefaultFloat* Literal = FindMemberLiteral<UMetasoundEditorGraphMemberDefaultFloat>(DocBuilder, Input))
		{
			Settings = MakeFloatSettings(*Literal);
		}
		else
		{
			Settings = MakeFloatSettings(*GetDefault<UMetasoundEditorGraphMemberDefaultFloat>());
			if (!DocBuilder.IsPreset())
			{
				Settings.Widget = FindScriptEnumName(GetFloatWidgetNames(), GetDefault<UMetasoundEditorSettings>()->DefaultInputWidgetType);
			}
		}
		Settings.Range = ApplyEditorRange(DocBuilder, Input, Settings.Range);
		return Settings;
	}

	TValueOrError<FMetaSoundFloatSettings, FString> ReadFloatSettings(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input)
	{
		if (TValueOrError<void, FString> KindCheck = CheckMemberSettingsKind(Input, EMemberSettingsKind::Float); KindCheck.HasError())
		{
			return MakeError(KindCheck.StealError());
		}
		return MakeValue(GetFloatSettings(DocBuilder, Input));
	}

	bool AreFloatSettingsEqual(const FMetaSoundFloatSettings& Settings, const FMetaSoundFloatSettings& OtherSettings)
	{
		return Settings.bClampDefault == OtherSettings.bClampDefault
			&& AreRangesNearlyEqual(Settings.Range, OtherSettings.Range)
			&& Settings.Widget == OtherSettings.Widget
			&& Settings.WidgetOrientation == OtherSettings.WidgetOrientation
			&& Settings.WidgetUnit == OtherSettings.WidgetUnit
			&& Settings.bVolumeOutputLinear == OtherSettings.bVolumeOutputLinear
			&& AreRangesNearlyEqual(Settings.VolumeDecibelRange, OtherSettings.VolumeDecibelRange);
	}

	TValueOrError<void, FString> CheckRange(const FVector2D& Range, const TCHAR* FieldName)
	{
		constexpr double MaxFloat = TNumericLimits<float>::Max();
		if (!(FMath::Abs(Range.X) <= MaxFloat) || !(FMath::Abs(Range.Y) <= MaxFloat))
		{
			return MakeError(FString::Printf(TEXT("%s (%g, %g) must be finite and fit in a float, within +/-%g"), FieldName, Range.X, Range.Y, MaxFloat));
		}
		if (Range.X > Range.Y)
		{
			return MakeError(FString::Printf(TEXT("%s's X (%g) is above its Y (%g)"), FieldName, Range.X, Range.Y));
		}
		return MakeValue();
	}

	struct FFloatSettingsWrite
	{
		FMetaSoundFloatSettings Current;
		FMetaSoundFloatSettings Settings;
		EMetasoundMemberDefaultWidget Widget = EMetasoundMemberDefaultWidget::None;
		EAudioUnitsValueType WidgetUnit = EAudioUnitsValueType::Linear;
	};

	TValueOrError<FFloatSettingsWrite, FString> ResolveFloatSettingsWrite(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input, const FMetaSoundFloatSettings& Settings)
	{
		if (TValueOrError<void, FString> KindCheck = CheckMemberSettingsKind(Input, EMemberSettingsKind::Float); KindCheck.HasError())
		{
			return MakeError(KindCheck.StealError());
		}
		if (TValueOrError<void, FString> RangeCheck = CheckRange(Settings.Range, TEXT("Range")); RangeCheck.HasError())
		{
			return MakeError(RangeCheck.StealError());
		}
		if (TValueOrError<void, FString> RangeCheck = CheckRange(Settings.VolumeDecibelRange, TEXT("VolumeDecibelRange")); RangeCheck.HasError())
		{
			return MakeError(RangeCheck.StealError());
		}

		FFloatSettingsWrite Write;
		Write.Settings = Settings;
		TValueOrError<EMetasoundMemberDefaultWidget, FString> Widget = FindScriptEnumValue(GetFloatWidgetNames(), Settings.Widget, TEXT("float widget"), TEXT("GetGraphInputWidgetNames"));
		if (Widget.HasError())
		{
			return MakeError(Widget.StealError());
		}
		Write.Widget = Widget.GetValue();
		TValueOrError<EAudioUnitsValueType, FString> WidgetUnit = FindScriptEnumValue(GetFloatWidgetUnitNames(), Settings.WidgetUnit, TEXT("widget unit"), TEXT("GetWidgetUnitNames"));
		if (WidgetUnit.HasError())
		{
			return MakeError(WidgetUnit.StealError());
		}
		Write.WidgetUnit = WidgetUnit.GetValue();

		Write.Current = GetFloatSettings(DocBuilder, Input);
		const bool bWidgetUnchanged = Settings.Widget == Write.Current.Widget && Settings.WidgetUnit == Write.Current.WidgetUnit;
		const bool bHasWidget = Write.Widget != EMetasoundMemberDefaultWidget::None;
		const bool bVolumeWidget = bHasWidget && Write.WidgetUnit == EAudioUnitsValueType::Volume;
		const bool bRangeFromDecibels = bVolumeWidget && Settings.bVolumeOutputLinear;
		if (bVolumeWidget)
		{
			const TCHAR* DecibelFieldName = bRangeFromDecibels ? TEXT("VolumeDecibelRange") : TEXT("Range");
			const FVector2D& DecibelRange = bRangeFromDecibels ? Settings.VolumeDecibelRange : Settings.Range;
			const FVector2D& CurrentDecibelRange = bRangeFromDecibels ? Write.Current.VolumeDecibelRange : Write.Current.Range;
			const bool bDecibelRangeUnchanged = bWidgetUnchanged && Settings.bVolumeOutputLinear == Write.Current.bVolumeOutputLinear
				&& AreRangesNearlyEqual(DecibelRange, CurrentDecibelRange);
			if (!bDecibelRangeUnchanged && (DecibelRange.X < SAudioVolumeRadialSlider::MinDbValue || DecibelRange.Y > SAudioVolumeRadialSlider::MaxDbValue))
			{
				return MakeError(FString::Printf(TEXT("%s (%g, %g) is outside the Volume widget's limits (%g, %g) dB"), DecibelFieldName,
					DecibelRange.X, DecibelRange.Y, SAudioVolumeRadialSlider::MinDbValue, SAudioVolumeRadialSlider::MaxDbValue));
			}
		}

		if (bRangeFromDecibels)
		{
			const FVector2D& DecibelRange = Settings.VolumeDecibelRange;
			const FVector2D DecibelLinearRange(ConvertVolumeWidgetDecibelsToLinear(DecibelRange.X), ConvertVolumeWidgetDecibelsToLinear(DecibelRange.Y));
			if (!AreRangesNearlyEqual(Settings.Range, DecibelLinearRange) && !AreRangesNearlyEqual(Settings.Range, Write.Current.Range))
			{
				return MakeError(FString::Printf(TEXT("With linear output, a Volume widget computes Range from VolumeDecibelRange: (%g, %g). Set VolumeDecibelRange, and pass that Range or the one Get returned"),
					DecibelLinearRange.X, DecibelLinearRange.Y));
			}
			Write.Settings.Range = DecibelLinearRange;
		}
		const FVector2D RequestedRange = Write.Settings.Range;
		Write.Settings.Range = ApplyEditorRange(DocBuilder, Input, RequestedRange);

		const bool bFrequencyRangeUnchanged = bWidgetUnchanged && AreRangesNearlyEqual(Settings.Range, Write.Current.Range);
		if (bHasWidget && Write.WidgetUnit == EAudioUnitsValueType::Frequency && Write.Settings.Range.X < 1.0f && !bFrequencyRangeUnchanged)
		{
			if (AreRangesNearlyEqual(RequestedRange, Write.Settings.Range))
			{
				return MakeError(FString::Printf(TEXT("A Frequency widget needs a Range starting at 1 or above, such as (20, 20000). Range's X is %g"), Write.Settings.Range.X));
			}
			return MakeError(FString::Printf(TEXT("A Frequency widget needs a Range starting at 1 or above. The editor widens Range to cover the default, which gives (%g, %g). Set the default first"),
				Write.Settings.Range.X, Write.Settings.Range.Y));
		}
		return MakeValue(MoveTemp(Write));
	}

	TValueOrError<void, FString> SetFloatSettings(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input, const FMetaSoundFloatSettings& Settings)
	{
		TValueOrError<FFloatSettingsWrite, FString> Resolved = ResolveFloatSettingsWrite(DocBuilder, Input, Settings);
		if (Resolved.HasError())
		{
			return MakeError(Resolved.StealError());
		}
		const FFloatSettingsWrite& Write = Resolved.GetValue();
		const UMetasoundEditorGraphMemberDefaultFloat* Stored = FindMemberLiteral<UMetasoundEditorGraphMemberDefaultFloat>(DocBuilder, Input);
		const bool bStoredRangeCurrent = !Stored || AreRangesNearlyEqual(Stored->GetRange(), Write.Settings.Range);
		if (bStoredRangeCurrent && AreFloatSettingsEqual(Write.Current, Write.Settings))
		{
			return MakeValue();
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphInputFloatSettings", "Set MetaSound Input '{0}' Float Settings"), FText::FromName(Input.Name)));
		MetaSound.Modify();
		EditMemberLiteral<UMetasoundEditorGraphMemberDefaultFloat>(MetaSound, DocBuilder, Input, [&Write](UMetasoundEditorGraphMemberDefaultFloat& Literal)
		{
			Literal.ClampDefault = Write.Settings.bClampDefault;
			Literal.Range = Write.Settings.Range;
			Literal.WidgetType = Write.Widget;
			Literal.WidgetOrientation = Write.Settings.WidgetOrientation;
			Literal.WidgetUnitValueType = Write.WidgetUnit;
			Literal.VolumeWidgetUseLinearOutput = Write.Settings.bVolumeOutputLinear;
			Literal.VolumeWidgetDecibelRange = Write.Settings.VolumeDecibelRange;
		});
		FinishMemberMetadataEdit(MetaSound, Input.MemberID);
		return MakeValue();
	}

	TValueOrError<FName, FString> GetBoolWidget(const FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input)
	{
		if (TValueOrError<void, FString> KindCheck = CheckMemberSettingsKind(Input, EMemberSettingsKind::Bool); KindCheck.HasError())
		{
			return MakeError(KindCheck.StealError());
		}
		const UMetasoundEditorGraphMemberDefaultBool* Literal = FindMemberLiteral<UMetasoundEditorGraphMemberDefaultBool>(DocBuilder, Input);
		const EMetasoundBoolMemberDefaultWidget Widget = Literal ? Literal->WidgetType : GetDefault<UMetasoundEditorGraphMemberDefaultBool>()->WidgetType;
		return MakeValue(FindScriptEnumName(GetBoolWidgetNames(), Widget));
	}

	TValueOrError<void, FString> SetBoolWidget(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FMetadataInput& Input, FName WidgetName)
	{
		const TValueOrError<FName, FString> CurrentWidget = GetBoolWidget(DocBuilder, Input);
		if (CurrentWidget.HasError())
		{
			return MakeError(CurrentWidget.GetError());
		}
		const TValueOrError<EMetasoundBoolMemberDefaultWidget, FString> Widget = FindScriptEnumValue(GetBoolWidgetNames(), WidgetName, TEXT("bool widget"), TEXT("GetGraphInputWidgetNames"));
		if (Widget.HasError())
		{
			return MakeError(Widget.GetError());
		}
		if (CurrentWidget.GetValue() == WidgetName)
		{
			return MakeValue();
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphInputBoolWidget", "Set MetaSound Input '{0}' Widget"), FText::FromName(Input.Name)));
		MetaSound.Modify();
		const EMetasoundBoolMemberDefaultWidget NewWidget = Widget.GetValue();
		EditMemberLiteral<UMetasoundEditorGraphMemberDefaultBool>(MetaSound, DocBuilder, Input, [NewWidget](UMetasoundEditorGraphMemberDefaultBool& Literal)
		{
			Literal.WidgetType = NewWidget;
		});
		FinishMemberMetadataEdit(MetaSound, Input.MemberID);
		return MakeValue();
	}

	TValueOrError<void, FString> CheckMemberName(FName Name, const TCHAR* ParamName, const TCHAR* MemberKind)
	{
		const FString NameString = Name.ToString();
		if (Name.IsNone() || NameString.TrimStartAndEnd().IsEmpty())
		{
			return MakeError(FString::Printf(TEXT("%s must not be empty"), ParamName));
		}
		FText InvalidReason;
		if (!FName::IsValidXName(NameString, Metasound::Frontend::GetInvalidMemberNameCharacters(), &InvalidReason))
		{
			return MakeError(FString::Printf(TEXT("'%s' can't be a %s name: %s"), *NameString, MemberKind, *InvalidReason.ToString()));
		}
		return MakeValue();
	}

	TValueOrError<void, FString> CheckMemberNameIsFree(TConstArrayView<FName> OtherNames, FName Name, const FString& Owner, const TCHAR* MemberKind)
	{
		FName Namespace;
		FName ParameterName;
		::Audio::FParameterPath::SplitName(Name, Namespace, ParameterName);
		for (const FName OtherName : OtherNames)
		{
			if (OtherName == Name)
			{
				return MakeError(FString::Printf(TEXT("%s has a %s named '%s' already"), *Owner, MemberKind, *Name.ToString()));
			}
			if (OtherName == Namespace)
			{
				return MakeError(FString::Printf(TEXT("'%s' can't use namespace '%s': a %s has that name"), *Name.ToString(), *Namespace.ToString(), MemberKind));
			}
			FName OtherNamespace;
			FName OtherParameterName;
			::Audio::FParameterPath::SplitName(OtherName, OtherNamespace, OtherParameterName);
			if (OtherNamespace == Name)
			{
				return MakeError(FString::Printf(TEXT("'%s' is the namespace of %s '%s'"), *Name.ToString(), MemberKind, *OtherName.ToString()));
			}
		}
		return MakeValue();
	}

	TValueOrError<void, FString> CheckVariableName(const FMetasoundFrontendGraph& Graph, const FGuid& VariableID, FName Name, const TCHAR* ParamName)
	{
		TValueOrError<void, FString> NameCheck = CheckMemberName(Name, ParamName, TEXT("variable"));
		if (NameCheck.HasError())
		{
			return NameCheck;
		}
		TArray<FName> OtherNames;
		for (const FMetasoundFrontendVariable& Other : Graph.Variables)
		{
			if (Other.ID != VariableID)
			{
				OtherNames.Add(Other.Name);
			}
		}
		return CheckMemberNameIsFree(OtherNames, Name, TEXT("The page"), TEXT("variable"));
	}

	TValueOrError<void, FString> CheckGraphVertexName(
		const UObject& MetaSound,
		const FMetasoundFrontendDocument& Document,
		EMetasoundFrontendClassType MemberType,
		const FGuid& MemberNodeID,
		FName Name,
		const TCHAR* ParamName)
	{
		const bool bIsInput = MemberType == EMetasoundFrontendClassType::Input;
		const TCHAR* MemberKind = bIsInput ? TEXT("graph input") : TEXT("graph output");
		TValueOrError<void, FString> NameCheck = CheckMemberName(Name, ParamName, MemberKind);
		if (NameCheck.HasError())
		{
			return NameCheck;
		}
		const FMetasoundFrontendClassInterface& Interface = Document.RootGraph.GetDefaultInterface();
		TArray<FName> OtherNames;
		if (bIsInput)
		{
			for (const FMetasoundFrontendClassInput& Input : Interface.Inputs)
			{
				if (Input.NodeID != MemberNodeID)
				{
					OtherNames.Add(Input.Name);
				}
			}
		}
		else
		{
			for (const FMetasoundFrontendClassOutput& Output : Interface.Outputs)
			{
				if (Output.NodeID != MemberNodeID)
				{
					OtherNames.Add(Output.Name);
				}
			}
		}
		return CheckMemberNameIsFree(OtherNames, Name, FString::Printf(TEXT("'%s'"), *ToDisplayPath(&MetaSound)), MemberKind);
	}

	TValueOrError<void, FString> CheckConstructorDataType(FName DataTypeName, EMetasoundFrontendClassType MemberType)
	{
		Metasound::Frontend::FDataTypeRegistryInfo DataTypeInfo;
		if (!Metasound::Frontend::IDataTypeRegistry::Get().GetDataTypeInfo(DataTypeName, DataTypeInfo) || !DataTypeInfo.bIsConstructorType)
		{
			return MakeError(FString::Printf(TEXT("'%s' can't be the data type of a constructor %s. Call GetGraphMemberDataTypes and pick one whose bIsConstructorType is set"),
				*DataTypeName.ToString(), MemberType == EMetasoundFrontendClassType::Input ? TEXT("input") : TEXT("output")));
		}
		return MakeValue();
	}

	void SetOrClearSetNodeValue(FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, const FGuid& MutatorNodeID, const FMetasoundFrontendLiteral& Value)
	{
		using namespace Metasound;

		const FMetasoundFrontendVertex* Input = DocBuilder.FindNodeInput(MutatorNodeID, METASOUND_GET_PARAM_NAME(VariableNames::InputData), &PageID);
		if (!Input)
		{
			return;
		}
		bool bMatchesDefault = false;
		if (const TArray<FMetasoundFrontendClassInputDefault>* ClassDefaults = DocBuilder.FindNodeClassInputDefaults(MutatorNodeID, Input->Name, &PageID))
		{
			const FMetasoundFrontendClassInputDefault* ClassDefault = Frontend::FindPreferredPage(*ClassDefaults, UMetaSoundSettings::GetPageOrder());
			bMatchesDefault = ClassDefault && ClassDefault->Literal.IsEqual(Value);
		}
		if (!bMatchesDefault)
		{
			FMetasoundFrontendLiteral TypeDefault;
			TypeDefault.SetFromLiteral(Frontend::IDataTypeRegistry::Get().CreateDefaultLiteral(Input->TypeName));
			bMatchesDefault = Value.IsEqual(TypeDefault);
		}
		if (bMatchesDefault)
		{
			DocBuilder.RemoveNodeInputDefault(MutatorNodeID, Input->VertexID, &PageID);
		}
		else
		{
			DocBuilder.SetNodeInputDefault(MutatorNodeID, Input->VertexID, Value, &PageID);
		}
	}

	TValueOrError<FMetaSoundNodeInstance, FString> AddVariableNode(UObject* MetaSound, FName PageName, FName VariableName, EMetasoundFrontendClassType ClassType)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(DocBuilder, Page.PageID, PageName, VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.StealError());
		}
		const FMetasoundFrontendVariable* Variable = Found.GetValue();
		if (ClassType == EMetasoundFrontendClassType::VariableMutator && DocBuilder.FindNode(Variable->MutatorNodeID, &Page.PageID))
		{
			return MakeError(FString::Printf(TEXT("Variable '%s' has a Set node already, and can have only one"), *VariableName.ToString()));
		}

		FAssetEditTransaction Transaction(*MetaSound, FText::Format(LOCTEXT("AddVariableNode", "Add MetaSound Variable Node '{0}'"), FText::FromName(VariableName)));
		MetaSound->Modify();
		const FMetasoundFrontendNode* NewNode = nullptr;
		switch (ClassType)
		{
			case EMetasoundFrontendClassType::VariableAccessor:
				NewNode = DocBuilder.AddGraphVariableAccessorNode(VariableName, FGuid::NewGuid(), &Page.PageID);
				break;
			case EMetasoundFrontendClassType::VariableDeferredAccessor:
				NewNode = DocBuilder.AddGraphVariableDeferredAccessorNode(VariableName, FGuid::NewGuid(), &Page.PageID);
				break;
			case EMetasoundFrontendClassType::VariableMutator:
				NewNode = DocBuilder.AddGraphVariableMutatorNode(VariableName, FGuid::NewGuid(), &Page.PageID);
				break;
			default:
				checkNoEntry();
				break;
		}
		if (!NewNode)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused a node for variable '%s'. The output log has the reason"), *VariableName.ToString()));
		}
		return MakeValue(PlaceAddedNode(*MetaSound, DocBuilder, Page.PageID, NewNode->GetID()));
	}

	TValueOrError<void, FString> CheckObjectPathAllowed(const FString& PackageName)
	{
		FText Reason;
		if (!IAssetTools::Get().IsObjectPathAllowed(PackageName, &Reason))
		{
			return MakeError(FString::Printf(TEXT("the project doesn't allow an asset at '%s': %s"), *ToDisplayPath(PackageName), *Reason.ToString()));
		}
		if (FEditorFileUtils::IsMapPackageAsset(PackageName))
		{
			return MakeError(FString::Printf(TEXT("a map already exists at '%s'"), *ToDisplayPath(PackageName)));
		}
		return MakeValue();
	}

	TValueOrError<UObject*, FString> CreateMetaSound(UFactory& Factory, const TCHAR* AssetKind, const FString& InternalPackagePath, const FString& AssetName)
	{
		const TValueOrError<void, FString> PathCheck = CheckObjectPathAllowed(InternalPackagePath / AssetName);
		if (PathCheck.HasError())
		{
			return MakeError(PathCheck.GetError());
		}
		UObject* NewMetaSound = IAssetTools::Get().CreateAsset(AssetName, InternalPackagePath, Factory.GetSupportedClass(), &Factory);
		if (!NewMetaSound)
		{
			return MakeError(FString::Printf(TEXT("failed to create a %s at '%s'. The output log has the reason"), AssetKind, *ToDisplayPath(InternalPackagePath / AssetName)));
		}
		return MakeValue(NewMetaSound);
	}

	TValueOrError<void, FString> CheckPresetParent(const UObject& Parent)
	{
		if (!Parent.IsA<UMetaSoundSource>() && !Parent.IsA<UMetaSoundPatch>())
		{
			return MakeError(FString::Printf(TEXT("'%s' is a %s, not a MetaSound Source or Patch"), *ToDisplayPath(&Parent), *Parent.GetClass()->GetName()));
		}
		if (!Parent.IsAsset())
		{
			return MakeError(FString::Printf(TEXT("'%s' is not an asset"), *Parent.GetPathName()));
		}
		const TScriptInterface<const IMetaSoundDocumentInterface> ParentDocument(&Parent);
		if (!EnumHasAnyFlags(ParentDocument->GetConstDocument().RootGraph.Metadata.GetAccessFlags(), EMetasoundFrontendClassAccessFlags::Referenceable))
		{
			return MakeError(FString::Printf(TEXT("'%s' doesn't have the %s access flag, so it can't be a preset parent"),
				*ToDisplayPath(&Parent), *LexToString(EMetasoundFrontendClassAccessFlags::Referenceable)));
		}
		return MakeValue();
	}

	bool IsMetaSoundPreset(const UObject& MetaSound)
	{
		const IMetaSoundDocumentInterface* Document = Cast<const IMetaSoundDocumentInterface>(&MetaSound);
		if (!Document)
		{
			return false;
		}
		const Metasound::Frontend::FMetaSoundAssetClassInfo ClassInfo(*Document);
		return ClassInfo.bIsValid && ClassInfo.DocInfo.bIsPreset;
	}

	bool IsBuiltInPath(const FString& Path)
	{
		static const TSet<FString> BuiltInMountPoints = { TEXT("Script"), TEXT("Engine"), TEXT("Game") };
		const FStringView MountPoint = FPathViews::GetMountPointNameFromPath(Path);
		const uint32 Hash = GetTypeHash(MountPoint);
		return BuiltInMountPoints.ContainsByHash(Hash, MountPoint)
			|| IPluginManager::Get().GetBuiltInPluginNames().ContainsByHash(Hash, MountPoint);
	}

	TValueOrError<void, FString> CheckPresetParentInRestrictedMode(const UObject& Parent)
	{
		constexpr int32 MaxPresetChainDepth = 64;

		if (!UMetaSoundEditorSubsystem::IsRestrictedMode())
		{
			return MakeValue();
		}
		const FString Refused = FString::Printf(TEXT("'%s' can't be a preset parent in restricted (preset-only) mode"), *ToDisplayPath(&Parent));
		const UObject* Link = &Parent;
		for (int32 Depth = 0; Depth < MaxPresetChainDepth; ++Depth)
		{
			if (!IsMetaSoundPreset(*Link))
			{
				if (IsBuiltInPath(Link->GetPackage()->GetName()))
				{
					return MakeValue();
				}
				return MakeError(Link == &Parent
					? Refused + TEXT(". It isn't a built-in MetaSound")
					: FString::Printf(TEXT("%s. Its preset chain ends at '%s', which isn't a built-in MetaSound"), *Refused, *ToDisplayPath(Link)));
			}
			const FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(Link);
			const TArray<FMetasoundAssetBase*> Referenced = AssetBase ? AssetBase->GetReferencedAssets() : TArray<FMetasoundAssetBase*>();
			const UObject* Next = Referenced.Num() == 1 && Referenced[0] ? Referenced[0]->GetOwningAsset() : nullptr;
			if (!Next)
			{
				return MakeError(FString::Printf(TEXT("%s. '%s' in its preset chain doesn't reference exactly one MetaSound"), *Refused, *ToDisplayPath(Link)));
			}
			Link = Next;
		}
		return MakeError(FString::Printf(TEXT("%s. Its preset chain is longer than %d links"), *Refused, MaxPresetChainDepth));
	}

	TValueOrError<UObject*, FString> DuplicateOrCreatePreset(UObject& Parent, const FString& InternalPackagePath, const FString& AssetName)
	{
		const TValueOrError<void, FString> PathCheck = CheckObjectPathAllowed(InternalPackagePath / AssetName);
		if (PathCheck.HasError())
		{
			return MakeError(PathCheck.GetError());
		}
		UObject* NewPreset = nullptr;
		if (Parent.GetPackage()->bIsCookedForEditor)
		{
			UFactory* Factory = Parent.IsA<UMetaSoundSource>()
				? static_cast<UFactory*>(NewObject<UMetaSoundSourceFactory>())
				: static_cast<UFactory*>(NewObject<UMetaSoundFactory>());
			NewPreset = IAssetTools::Get().CreateAsset(AssetName, InternalPackagePath, Factory->GetSupportedClass(), Factory);
		}
		else
		{
			ObjectTools::FPackageGroupName PackageGroupName;
			PackageGroupName.PackageName = InternalPackagePath / AssetName;
			PackageGroupName.ObjectName = AssetName;
			TSet<UPackage*> ObjectsUserRefusedToFullyLoad;
			constexpr bool bPromptToOverwrite = false;
			NewPreset = ObjectTools::DuplicateSingleObject(&Parent, PackageGroupName, ObjectsUserRefusedToFullyLoad, bPromptToOverwrite);
			if (NewPreset)
			{
				const bool bWasAsset = NewPreset->IsAsset();
				NewPreset->SetFlags(RF_Public | RF_Standalone);
				if (!bWasAsset && NewPreset->IsAsset())
				{
					FAssetRegistryModule::AssetCreated(NewPreset);
				}
			}
		}
		if (!NewPreset)
		{
			return MakeError(FString::Printf(TEXT("failed to create a preset of '%s' at '%s'. The output log has the reason"),
				*ToDisplayPath(&Parent), *ToDisplayPath(InternalPackagePath / AssetName)));
		}
		UMetaSoundEditorSubsystem::GetChecked().InitPresetAsset(*NewPreset, Parent);
		NewPreset->MarkPackageDirty();
		return MakeValue(NewPreset);
	}

	FMetaSoundGraphMember MakeVariableMember(const FMetasoundFrontendVariable& Variable)
	{
		FMetaSoundGraphMember Member;
		Member.Name = Variable.Name;
		Member.DataType = Variable.TypeName;
		Member.DisplayName = Variable.DisplayName;
		Member.Description = Variable.Description;
		return Member;
	}

	TValueOrError<FMetaSoundGraphMember, FString> CreateGraphVertex(
		UObject& MetaSound,
		FMetaSoundFrontendDocumentBuilder& DocBuilder,
		EMetasoundFrontendClassType MemberType,
		FName MemberName,
		FName DataTypeName,
		bool bIsConstructor)
	{
		using namespace Metasound::Frontend;

		const bool bIsInput = MemberType == EMetasoundFrontendClassType::Input;
		const TCHAR* MemberKind = bIsInput ? TEXT("graph input") : TEXT("graph output");
		const FMetasoundFrontendDocument& Document = DocBuilder.GetConstDocumentChecked();
		TValueOrError<void, FString> NameCheck = CheckGraphVertexName(MetaSound, Document, MemberType, FGuid(), MemberName, bIsInput ? TEXT("InputName") : TEXT("OutputName"));
		if (NameCheck.HasError())
		{
			return MakeError(NameCheck.StealError());
		}
		TValueOrError<void, FString> DataTypeCheck = CheckGraphMemberDataType(DataTypeName);
		if (DataTypeCheck.HasError())
		{
			return MakeError(DataTypeCheck.StealError());
		}
		if (bIsConstructor)
		{
			TValueOrError<void, FString> ConstructorCheck = CheckConstructorDataType(DataTypeName, MemberType);
			if (ConstructorCheck.HasError())
			{
				return MakeError(ConstructorCheck.StealError());
			}
		}

		FAssetEditTransaction Transaction(MetaSound, FText::Format(bIsInput
			? LOCTEXT("CreateGraphInput", "Create MetaSound Graph Input '{0}'")
			: LOCTEXT("CreateGraphOutput", "Create MetaSound Graph Output '{0}'"), FText::FromName(MemberName)));
		MetaSound.Modify();
		FDocumentIDGenerator& IDGenerator = FDocumentIDGenerator::Get();
		const EMetasoundFrontendVertexAccessType AccessType = bIsConstructor ? EMetasoundFrontendVertexAccessType::Value : EMetasoundFrontendVertexAccessType::Reference;
		const FMetasoundFrontendNode* NewNode = nullptr;
		if (bIsInput)
		{
			FMetasoundFrontendClassInput ClassInput;
			ClassInput.Name = MemberName;
			ClassInput.TypeName = DataTypeName;
			ClassInput.VertexID = IDGenerator.CreateVertexID(Document);
			ClassInput.NodeID = IDGenerator.CreateNodeID(Document);
			ClassInput.AccessType = AccessType;
			ClassInput.InitDefault();
			NewNode = DocBuilder.AddGraphInput(MoveTemp(ClassInput));
		}
		else
		{
			FMetasoundFrontendClassOutput ClassOutput;
			ClassOutput.Name = MemberName;
			ClassOutput.TypeName = DataTypeName;
			ClassOutput.VertexID = IDGenerator.CreateVertexID(Document);
			ClassOutput.NodeID = IDGenerator.CreateNodeID(Document);
			ClassOutput.AccessType = AccessType;
			NewNode = DocBuilder.AddGraphOutput(MoveTemp(ClassOutput));
		}
		if (!NewNode)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused %s '%s'. The output log has the reason"), MemberKind, *MemberName.ToString()));
		}
		RegisterWithViewSync(MetaSound);

		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Created = FindGraphVertex(MetaSound, DocBuilder, MemberType, MemberName);
		check(Created.HasValue());
		return MakeValue(MakeMember(Document, *Created.GetValue(), MemberType));
	}

	TValueOrError<void, FString> RemoveGraphVertex(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, EMetasoundFrontendClassType MemberType, FName MemberName)
	{
		const bool bIsInput = MemberType == EMetasoundFrontendClassType::Input;
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found = FindGraphVertex(MetaSound, DocBuilder, MemberType, MemberName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FName InterfaceName = FindOwningInterface(DocBuilder.GetConstDocumentChecked(), *Found.GetValue(), MemberType);
		if (!InterfaceName.IsNone())
		{
			return MakeError(FString::Printf(TEXT("'%s' belongs to interface '%s'. Remove the interface instead"), *MemberName.ToString(), *InterfaceName.ToString()));
		}

		const FGuid MemberNodeID = Found.GetValue()->NodeID;
		TSet<FGuid> ModifiedNodeIDs;
		DocBuilder.GetConstDocumentChecked().RootGraph.IterateGraphPages([&DocBuilder, &ModifiedNodeIDs, MemberNodeID, MemberName, bIsInput](const FMetasoundFrontendGraph& Graph)
		{
			TSet<FGuid> PageNodeIDs = { MemberNodeID };
			if (bIsInput)
			{
				for (const FMetasoundFrontendNode* TemplateNode : DocBuilder.GetGraphInputTemplateNodes(MemberName, &Graph.PageID))
				{
					PageNodeIDs.Add(TemplateNode->GetID());
				}
			}
			AddNeighbourNodeIDs(Graph, PageNodeIDs);
			ModifiedNodeIDs.Append(MoveTemp(PageNodeIDs));
		});

		FAssetEditTransaction Transaction(MetaSound, FText::Format(bIsInput
			? LOCTEXT("RemoveGraphInput", "Remove MetaSound Graph Input '{0}'")
			: LOCTEXT("RemoveGraphOutput", "Remove MetaSound Graph Output '{0}'"), FText::FromName(MemberName)));
		MetaSound.Modify();
		const bool bRemoved = bIsInput ? DocBuilder.RemoveGraphInput(MemberName) : DocBuilder.RemoveGraphOutput(MemberName);
		if (!bRemoved)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused to remove graph %s '%s'. The output log has the reason"),
				bIsInput ? TEXT("input") : TEXT("output"), *MemberName.ToString()));
		}
		MarkNodesModified(MetaSound, ModifiedNodeIDs);
		RegisterWithViewSync(MetaSound);
		return MakeValue();
	}

	TValueOrError<FMetaSoundGraphMember, FString> CreatePageVariable(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, FName VariableName, FName DataTypeName)
	{
		const FMetasoundFrontendGraph& Graph = DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(PageID);
		TValueOrError<void, FString> Check = CheckVariableName(Graph, FGuid(), VariableName, TEXT("VariableName"));
		if (Check.HasError())
		{
			return MakeError(Check.StealError());
		}
		Check = CheckGraphMemberDataType(DataTypeName);
		if (Check.HasError())
		{
			return MakeError(Check.StealError());
		}

		FAssetEditTransaction Transaction(MetaSound, FText::Format(LOCTEXT("CreateGraphVariable", "Create MetaSound Variable '{0}'"), FText::FromName(VariableName)));
		MetaSound.Modify();
		const FMetasoundFrontendVariable* Variable = DocBuilder.AddGraphVariable(VariableName, DataTypeName, nullptr, nullptr, nullptr, &PageID);
		if (!Variable)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused variable '%s'. The output log has the reason"), *VariableName.ToString()));
		}
		const FMetaSoundGraphMember Member = MakeVariableMember(*Variable);
		RegisterWithViewSync(MetaSound);
		return MakeValue(Member);
	}

	TValueOrError<void, FString> RemovePageVariable(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FGuid& PageID, FName PageName, FName VariableName)
	{
		const TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(DocBuilder, PageID, PageName, VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetasoundFrontendVariable& Variable = *Found.GetValue();
		const FGuid VariableID = Variable.ID;
		TSet<FGuid> ModifiedNodeIDs = { Variable.VariableNodeID, Variable.MutatorNodeID };
		ModifiedNodeIDs.Append(Variable.AccessorNodeIDs);
		ModifiedNodeIDs.Append(Variable.DeferredAccessorNodeIDs);
		ModifiedNodeIDs.Remove(FGuid());
		AddNeighbourNodeIDs(DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(PageID), ModifiedNodeIDs);

		FAssetEditTransaction Transaction(MetaSound, FText::Format(LOCTEXT("RemoveGraphVariable", "Remove MetaSound Variable '{0}'"), FText::FromName(VariableName)));
		MetaSound.Modify();
		if (!DocBuilder.RemoveGraphVariable(VariableName, &PageID))
		{
			Transaction.Cancel();
			return MakeError(FString::Printf(TEXT("The document refused to remove variable '%s'. The output log has the reason"), *VariableName.ToString()));
		}
		bool bOtherPageHasVariable = false;
		DocBuilder.GetConstDocumentChecked().RootGraph.IterateGraphPages([&bOtherPageHasVariable, VariableID](const FMetasoundFrontendGraph& Graph)
		{
			bOtherPageHasVariable |= Graph.Variables.ContainsByPredicate([VariableID](const FMetasoundFrontendVariable& Other) { return Other.ID == VariableID; });
		});
		if (!bOtherPageHasVariable)
		{
			DocBuilder.ClearMemberMetadata(VariableID);
		}
		MarkNodesModified(MetaSound, ModifiedNodeIDs);
		RegisterWithViewSync(MetaSound);
		return MakeValue();
	}

	const FMetasoundFrontendVersion* FindDeclaredInterface(const FMetasoundFrontendDocument& Document, FName InterfaceName)
	{
		for (const FMetasoundFrontendVersion& Version : Document.Interfaces)
		{
			if (Version.Name == InterfaceName)
			{
				return &Version;
			}
		}
		return nullptr;
	}

	TValueOrError<void, FString> CheckInterfaceModifiable(const UObject& MetaSound, const FMetasoundFrontendInterface& Interface)
	{
		const UClass& BaseClass = CastChecked<const IMetaSoundDocumentInterface>(&MetaSound)->GetBaseMetaSoundUClass();
		const FTopLevelAssetPath ClassPath = BaseClass.GetClassPathName();
		const FMetasoundFrontendInterfaceUClassOptions* Options = Interface.Metadata.UClassOptions.FindByPredicate(
			[&ClassPath](const FMetasoundFrontendInterfaceUClassOptions& Candidate) { return Candidate.ClassPath == ClassPath; });
		if (!Options || Options->bIsModifiable)
		{
			return MakeValue();
		}
		const FName InterfaceName = Interface.Metadata.Version.Name;
		const bool bIsOutputFormat = Algo::AnyOf(Metasound::Engine::GetOutputAudioFormatInfo(),
			[InterfaceName](const Metasound::Engine::FOutputAudioFormatInfoPair& Pair) { return Pair.Value.InterfaceVersion.Name == InterfaceName; });
		if (bIsOutputFormat && MetaSound.IsA<UMetaSoundSource>())
		{
			return MakeError(FString::Printf(TEXT("A Source's output format interface can't be added or removed. Call SetMetaSoundOutputFormat to change '%s' to another format"),
				*ToDisplayPath(&MetaSound)));
		}
		return MakeError(FString::Printf(TEXT("Interface '%s' can't be added to or removed from a %s"), *InterfaceName.ToString(), *BaseClass.GetName()));
	}

	TValueOrError<void, FString> CheckInterfaceOffered(FName InterfaceName)
	{
		const bool bIsChannelAgnosticFormat = InterfaceName == Metasound::Engine::InputFormatChannelAgnosticInterface::GetVersion().Name
			|| InterfaceName == Metasound::Engine::OutputFormatChannelAgnosticInterface::GetVersion().Name;
		if (bIsChannelAgnosticFormat && !Metasound::Frontend::IsNodeClassOffered(EMetasoundFrontendClassAccessFlags::Experimental))
		{
			return MakeError(FString::Printf(TEXT("Interface '%s' is experimental, and experimental MetaSound classes are hidden in this editor"), *InterfaceName.ToString()));
		}
		return MakeValue();
	}

	TArray<FName> GetInterfaceMemberNames(const FMetasoundFrontendInterface& Interface)
	{
		TArray<FName> Names;
		Algo::Transform(Interface.Inputs, Names, &FMetasoundFrontendClassInput::Name);
		Algo::Transform(Interface.Outputs, Names, &FMetasoundFrontendClassOutput::Name);
		return Names;
	}

	TValueOrError<void, FString> CheckInterfaceMemberNamesFree(const UObject& MetaSound, const FMetasoundFrontendDocument& Document, const FMetasoundFrontendInterface& Interface, TConstArrayView<FName> ReplacedNames)
	{
		const FMetasoundFrontendClassInterface& GraphInterface = Document.RootGraph.GetDefaultInterface();
		TArray<FString> Clashes;
		for (const FMetasoundFrontendClassInput& Input : Interface.Inputs)
		{
			const bool bIsTaken = GraphInterface.Inputs.ContainsByPredicate([&Input](const FMetasoundFrontendClassInput& Existing) { return Existing.Name == Input.Name; });
			if (bIsTaken && !ReplacedNames.Contains(Input.Name))
			{
				Clashes.Add(FString::Printf(TEXT("input '%s'"), *Input.Name.ToString()));
			}
		}
		for (const FMetasoundFrontendClassOutput& Output : Interface.Outputs)
		{
			const bool bIsTaken = GraphInterface.Outputs.ContainsByPredicate([&Output](const FMetasoundFrontendClassOutput& Existing) { return Existing.Name == Output.Name; });
			if (bIsTaken && !ReplacedNames.Contains(Output.Name))
			{
				Clashes.Add(FString::Printf(TEXT("output '%s'"), *Output.Name.ToString()));
			}
		}
		if (Clashes.IsEmpty())
		{
			return MakeValue();
		}
		return MakeError(FString::Printf(TEXT("'%s' has graph %s already, and interface '%s' declares the same names. Remove or rename them first"),
			*ToDisplayPath(&MetaSound), *FString::Join(Clashes, TEXT(", graph ")), *Interface.Metadata.Version.Name.ToString()));
	}

	TValueOrError<void, FString> ModifyMetaSoundInterfaces(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, const FText& TransactionName,
		TArray<FMetasoundFrontendInterface> InterfacesToRemove, TArray<FMetasoundFrontendInterface> InterfacesToAdd)
	{
		FAssetEditTransaction Transaction(MetaSound, TransactionName);
		MetaSound.Modify();
		Metasound::Frontend::FModifyInterfaceOptions Options(MoveTemp(InterfacesToRemove), MoveTemp(InterfacesToAdd));
		Options.bSetDefaultNodeLocations = false;
		if (!DocBuilder.ModifyInterfaces(MoveTemp(Options)))
		{
			Transaction.Cancel();
			return MakeError(FString(TEXT("The document refused the interface change. The output log has the reason")));
		}
		MarkDocumentModified(MetaSound);
		RegisterWithViewSync(MetaSound);
		return MakeValue();
	}

	TValueOrError<void, FString> AddInterface(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, FName InterfaceName)
	{
		FMetasoundFrontendInterface Interface;
		if (!Metasound::Frontend::ISearchEngine::Get().FindInterfaceWithHighestVersion(InterfaceName, Interface))
		{
			return MakeError(FString::Printf(TEXT("No registered MetaSound interface '%s'. Call GetAllInterfaces to list the names"), *InterfaceName.ToString()));
		}
		const FMetasoundFrontendDocument& Document = DocBuilder.GetConstDocumentChecked();
		if (const FMetasoundFrontendVersion* Declared = FindDeclaredInterface(Document, InterfaceName))
		{
			return MakeError(FString::Printf(TEXT("'%s' declares interface '%s' already"), *ToDisplayPath(&MetaSound), *Declared->ToString()));
		}
		TValueOrError<void, FString> Check = CheckInterfaceModifiable(MetaSound, Interface);
		if (Check.HasError())
		{
			return Check;
		}
		Check = CheckInterfaceOffered(InterfaceName);
		if (Check.HasError())
		{
			return Check;
		}
		Check = CheckInterfaceMemberNamesFree(MetaSound, Document, Interface, { });
		if (Check.HasError())
		{
			return Check;
		}
		const FText TransactionName = FText::Format(LOCTEXT("AddMetaSoundInterface", "Add MetaSound Interface '{0}'"), FText::FromString(Interface.Metadata.Version.ToString()));
		return ModifyMetaSoundInterfaces(MetaSound, DocBuilder, TransactionName, { }, { MoveTemp(Interface) });
	}

	TValueOrError<void, FString> RemoveInterface(UObject& MetaSound, FMetaSoundFrontendDocumentBuilder& DocBuilder, FName InterfaceName)
	{
		const FMetasoundFrontendVersion* Declared = FindDeclaredInterface(DocBuilder.GetConstDocumentChecked(), InterfaceName);
		if (!Declared)
		{
			return MakeError(FString::Printf(TEXT("'%s' doesn't declare interface '%s'. Call GetMetaSoundInterfaces to list them"), *ToDisplayPath(&MetaSound), *InterfaceName.ToString()));
		}
		FMetasoundFrontendInterface Interface;
		if (!Metasound::Frontend::IInterfaceRegistry::Get().FindInterface(*Declared, Interface))
		{
			return MakeError(FString::Printf(TEXT("Interface '%s' isn't registered, so its members are unknown"), *Declared->ToString()));
		}
		const TValueOrError<void, FString> Check = CheckInterfaceModifiable(MetaSound, Interface);
		if (Check.HasError())
		{
			return Check;
		}
		const FText TransactionName = FText::Format(LOCTEXT("RemoveMetaSoundInterface", "Remove MetaSound Interface '{0}'"), FText::FromString(Interface.Metadata.Version.ToString()));
		return ModifyMetaSoundInterfaces(MetaSound, DocBuilder, TransactionName, { MoveTemp(Interface) }, { });
	}

	TValueOrError<UMetaSoundSource*, FString> CastToSource(UObject& MetaSound)
	{
		if (UMetaSoundSource* Source = Cast<UMetaSoundSource>(&MetaSound))
		{
			return MakeValue(Source);
		}
		return MakeError(FString::Printf(TEXT("'%s' is a %s. Only a MetaSound Source has an output format"), *ToDisplayPath(&MetaSound), *MetaSound.GetClass()->GetName()));
	}

	TValueOrError<void, FString> SetOutputFormat(UMetaSoundSource& Source, UMetaSoundBuilderBase& Builder, EMetaSoundOutputAudioFormat OutputFormat)
	{
		using namespace Metasound::Engine;

		const FOutputAudioFormatInfo* FormatInfo = GetOutputAudioFormatInfo().Find(OutputFormat);
		if (!FormatInfo)
		{
			return MakeError(FString::Printf(TEXT("%d isn't an output format"), static_cast<int32>(OutputFormat)));
		}
		if (Source.OutputFormat == OutputFormat)
		{
			return MakeValue();
		}
		TValueOrError<void, FString> Check = CheckInterfaceOffered(FormatInfo->InterfaceVersion.Name);
		if (Check.HasError())
		{
			return Check;
		}
		FMetasoundFrontendInterface FormatInterface;
		if (!Metasound::Frontend::IInterfaceRegistry::Get().FindInterface(FormatInfo->InterfaceVersion, FormatInterface))
		{
			return MakeError(FString::Printf(TEXT("Interface '%s' isn't registered"), *FormatInfo->InterfaceVersion.ToString()));
		}
		const FMetasoundFrontendDocument& Document = Builder.GetConstBuilder().GetConstDocumentChecked();
		TArray<FName> ReplacedNames;
		for (const FOutputAudioFormatInfoPair& Pair : GetOutputAudioFormatInfo())
		{
			FMetasoundFrontendInterface DeclaredFormatInterface;
			if (Document.Interfaces.Contains(Pair.Value.InterfaceVersion)
				&& Metasound::Frontend::IInterfaceRegistry::Get().FindInterface(Pair.Value.InterfaceVersion, DeclaredFormatInterface))
			{
				ReplacedNames.Append(GetInterfaceMemberNames(DeclaredFormatInterface));
			}
		}
		Check = CheckInterfaceMemberNamesFree(Source, Document, FormatInterface, ReplacedNames);
		if (Check.HasError())
		{
			return Check;
		}

		UMetaSoundSourceBuilder* SourceBuilder = Cast<UMetaSoundSourceBuilder>(&Builder);
		if (!SourceBuilder)
		{
			return MakeError(FString::Printf(TEXT("'%s' has no Source builder"), *ToDisplayPath(&Source)));
		}
		const TSharedPtr<Metasound::Editor::FEditor> Editor = Metasound::Editor::FGraphBuilder::GetEditorForMetasound(Source);
		if (Editor.IsValid())
		{
			Editor->Stop();
		}
		FAssetEditTransaction Transaction(Source, LOCTEXT("SetMetaSoundOutputFormat", "Set MetaSound Output Format"));
		Source.Modify();
		const EMetaSoundOutputAudioFormat PreviousFormat = Source.OutputFormat;
		Source.OutputFormat = OutputFormat;
		EMetaSoundBuilderResult Result = EMetaSoundBuilderResult::Failed;
		SourceBuilder->SetFormat(OutputFormat, Result);
		if (Result != EMetaSoundBuilderResult::Succeeded)
		{
			Source.OutputFormat = PreviousFormat;
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString(TEXT("The document refused the output format change. The output log has the reason")));
		}
		Source.ConformObjectToDocument();
		MarkDocumentModified(Source);
		RegisterWithViewSync(Source);
		if (Editor.IsValid())
		{
			Editor->CreateAnalyzers(Source);
		}
		return MakeValue();
	}

	struct FPageEdgeSnapshot
	{
		FGuid PageID;
		TArray<FMetasoundFrontendEdge> FrontendEdges;
		TArray<FMetaSoundGraphEdge> Edges;
	};

	TArray<FPageEdgeSnapshot> SnapshotPageEdges(const FMetaSoundFrontendDocumentBuilder& DocBuilder, TConstArrayView<FGuid> PageIDs)
	{
		TArray<FPageEdgeSnapshot> Snapshots;
		const FMetasoundFrontendGraphClass& RootGraph = DocBuilder.GetConstDocumentChecked().RootGraph;
		for (const FGuid& PageID : PageIDs)
		{
			FPageEdgeSnapshot& Snapshot = Snapshots.AddDefaulted_GetRef();
			Snapshot.PageID = PageID;
			Snapshot.FrontendEdges = RootGraph.FindConstGraphChecked(PageID).Edges;
			const FNodeIndex Index(DocBuilder, PageID);
			Algo::Transform(Snapshot.FrontendEdges, Snapshot.Edges, [&DocBuilder, &Index, &PageID](const FMetasoundFrontendEdge& Edge)
			{
				return MakeGraphEdge(DocBuilder, Index, PageID, Edge);
			});
		}
		return Snapshots;
	}

	TArray<FMetaSoundPageEdges> FindDroppedEdges(const FMetaSoundFrontendDocumentBuilder& DocBuilder, TConstArrayView<FPageEdgeSnapshot> Snapshots, TSet<FGuid>& OutEndNodeIDs)
	{
		TArray<FMetaSoundPageEdges> Dropped;
		const FMetasoundFrontendGraphClass& RootGraph = DocBuilder.GetConstDocumentChecked().RootGraph;
		for (const FPageEdgeSnapshot& Snapshot : Snapshots)
		{
			const FMetasoundFrontendGraph* Graph = RootGraph.FindConstGraph(Snapshot.PageID);
			FMetaSoundPageEdges PageEdges;
			PageEdges.PageName = UMetaSoundSettings::GetPageName(Snapshot.PageID);
			for (int32 Index = 0; Index < Snapshot.FrontendEdges.Num(); ++Index)
			{
				const FMetasoundFrontendEdge& FrontendEdge = Snapshot.FrontendEdges[Index];
				if (Graph && Graph->Edges.Contains(FrontendEdge))
				{
					continue;
				}
				PageEdges.Edges.Add(Snapshot.Edges[Index]);
				OutEndNodeIDs.Add(FrontendEdge.FromNodeID);
				OutEndNodeIDs.Add(FrontendEdge.ToNodeID);
			}
			if (!PageEdges.Edges.IsEmpty())
			{
				Dropped.Add(MoveTemp(PageEdges));
			}
		}
		return Dropped;
	}

	TValueOrError<FMetaSoundDataTypeChange, FString> SetGraphVertexDataType(
		UObject& MetaSound,
		FMetaSoundFrontendDocumentBuilder& DocBuilder,
		EMetasoundFrontendClassType MemberType,
		FName MemberName,
		FName DataTypeName)
	{
		const bool bIsInput = MemberType == EMetasoundFrontendClassType::Input;
		TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found = FindGraphVertex(MetaSound, DocBuilder, MemberType, MemberName);
		if (Found.HasError())
		{
			return MakeError(Found.StealError());
		}
		const FMetasoundFrontendDocument& Document = DocBuilder.GetConstDocumentChecked();
		const FMetasoundFrontendClassVertex& Vertex = *Found.GetValue();
		const FName InterfaceName = FindOwningInterface(Document, Vertex, MemberType);
		if (!InterfaceName.IsNone())
		{
			return MakeError(FString::Printf(TEXT("'%s' belongs to interface '%s', which sets its data type"), *MemberName.ToString(), *InterfaceName.ToString()));
		}
		TValueOrError<void, FString> DataTypeCheck = CheckGraphMemberDataType(DataTypeName);
		if (DataTypeCheck.HasError())
		{
			return MakeError(DataTypeCheck.StealError());
		}

		FMetaSoundDataTypeChange Change;
		if (Vertex.TypeName == DataTypeName)
		{
			Change.Member = MakeMember(Document, Vertex, MemberType);
			return MakeValue(MoveTemp(Change));
		}

		const FGuid MemberNodeID = Vertex.NodeID;
		TArray<FGuid> PageIDs;
		Document.RootGraph.IterateGraphPages([&PageIDs](const FMetasoundFrontendGraph& Graph) { PageIDs.Add(Graph.PageID); });
		const TArray<FPageEdgeSnapshot> Snapshots = SnapshotPageEdges(DocBuilder, PageIDs);

		if (GEditor)
		{
			GEditor->ResetPreviewAudioComponent();
		}
		FAssetEditTransaction Transaction(MetaSound, bIsInput
			? LOCTEXT("SetGraphInputDataType", "Set MetaSound Graph Input DataType")
			: LOCTEXT("SetGraphOutputDataType", "Set MetaSound Graph Output DataType"));
		MetaSound.Modify();
		const bool bRetyped = bIsInput
			? DocBuilder.SetGraphInputDataType(MemberName, DataTypeName)
			: DocBuilder.SetGraphOutputDataType(MemberName, DataTypeName);
		if (!bRetyped)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused data type '%s' for '%s'. The output log has the reason"),
				*DataTypeName.ToString(), *MemberName.ToString()));
		}

		TSet<FGuid> ModifiedNodeIDs;
		Change.DroppedEdges = FindDroppedEdges(DocBuilder, Snapshots, ModifiedNodeIDs);
		Change.Member = MakeMember(Document, *FindGraphVertex(MetaSound, DocBuilder, MemberType, MemberName).GetValue(), MemberType);
		MarkNodesModified(MetaSound, ModifiedNodeIDs);
		FinishGraphVertexEdit(MetaSound, MemberNodeID);
		return MakeValue(MoveTemp(Change));
	}

	TValueOrError<void, FString> SetGraphVertexName(
		UObject& MetaSound,
		FMetaSoundFrontendDocumentBuilder& DocBuilder,
		EMetasoundFrontendClassType MemberType,
		FName MemberName,
		FName NewName)
	{
		const bool bIsInput = MemberType == EMetasoundFrontendClassType::Input;
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found =
			FindEditableGraphVertex(MetaSound, DocBuilder, MemberType, MemberName, TEXT("name"), EInterfaceMemberEdit::Refuse);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetasoundFrontendClassVertex& Vertex = *Found.GetValue();
		if (Vertex.Name.IsEqual(NewName, ENameCase::CaseSensitive))
		{
			return MakeValue();
		}
		if (Vertex.Name == NewName)
		{
			return MakeError(FString::Printf(TEXT("'%s' differs from '%s' only in case, which a rename can't change"), *NewName.ToString(), *Vertex.Name.ToString()));
		}
		const FGuid MemberNodeID = Vertex.NodeID;
		TValueOrError<void, FString> NameCheck = CheckGraphVertexName(MetaSound, DocBuilder.GetConstDocumentChecked(), MemberType, MemberNodeID, NewName, TEXT("NewName"));
		if (NameCheck.HasError())
		{
			return NameCheck;
		}

		if (bIsInput && GEditor)
		{
			GEditor->ResetPreviewAudioComponent();
		}
		FAssetEditTransaction Transaction(MetaSound, FText::Format(LOCTEXT("SetGraphMemberName", "Rename MetaSound {0} '{1}' to '{2}'"),
			GetMemberLabel(MemberType), FText::FromName(MemberName), FText::FromName(NewName)));
		MetaSound.Modify();
		const bool bRenamed = bIsInput
			? DocBuilder.SetGraphInputName(MemberName, NewName)
			: DocBuilder.SetGraphOutputName(MemberName, NewName);
		if (!bRenamed)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused name '%s' for '%s'. The output log has the reason"), *NewName.ToString(), *MemberName.ToString()));
		}
		FinishGraphVertexEdit(MetaSound, MemberNodeID);
		return MakeValue();
	}

	TValueOrError<TArray<FMetaSoundPageEdges>, FString> SetGraphVertexIsConstructor(
		UObject& MetaSound,
		FMetaSoundFrontendDocumentBuilder& DocBuilder,
		EMetasoundFrontendClassType MemberType,
		FName MemberName,
		bool bIsConstructor)
	{
		const bool bIsInput = MemberType == EMetasoundFrontendClassType::Input;
		const TValueOrError<const FMetasoundFrontendClassVertex*, FString> Found =
			FindEditableGraphVertex(MetaSound, DocBuilder, MemberType, MemberName, TEXT("constructor flag"), EInterfaceMemberEdit::Refuse);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetasoundFrontendClassVertex& Vertex = *Found.GetValue();
		const EMetasoundFrontendVertexAccessType AccessType = bIsConstructor ? EMetasoundFrontendVertexAccessType::Value : EMetasoundFrontendVertexAccessType::Reference;
		if (Vertex.AccessType == AccessType)
		{
			return MakeValue();
		}
		if (bIsConstructor)
		{
			TValueOrError<void, FString> ConstructorCheck = CheckConstructorDataType(Vertex.TypeName, MemberType);
			if (ConstructorCheck.HasError())
			{
				return MakeError(ConstructorCheck.StealError());
			}
		}
		else if (!Metasound::Frontend::IDataTypeRegistry::Get().IsRegistered(Vertex.TypeName))
		{
			return MakeError(FString::Printf(TEXT("'%s' has data type '%s', which isn't registered, so its node can't change"),
				*MemberName.ToString(), *Vertex.TypeName.ToString()));
		}

		const FGuid MemberNodeID = Vertex.NodeID;
		TArray<FGuid> PageIDs;
		DocBuilder.GetConstDocumentChecked().RootGraph.IterateGraphPages([&PageIDs](const FMetasoundFrontendGraph& Graph) { PageIDs.Add(Graph.PageID); });
		const TArray<FPageEdgeSnapshot> Snapshots = SnapshotPageEdges(DocBuilder, PageIDs);

		if (GEditor)
		{
			GEditor->ResetPreviewAudioComponent();
		}
		FAssetEditTransaction Transaction(MetaSound, FText::Format(LOCTEXT("SetGraphMemberIsConstructor", "Set MetaSound {0} '{1}' Constructor"),
			GetMemberLabel(MemberType), FText::FromName(MemberName)));
		MetaSound.Modify();
		const bool bSet = bIsInput
			? DocBuilder.SetGraphInputAccessType(MemberName, AccessType)
			: DocBuilder.SetGraphOutputAccessType(MemberName, AccessType);
		if (!bSet)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused the constructor change for '%s'. The output log has the reason"), *MemberName.ToString()));
		}

		TSet<FGuid> ModifiedNodeIDs;
		TArray<FMetaSoundPageEdges> DroppedEdges = FindDroppedEdges(DocBuilder, Snapshots, ModifiedNodeIDs);
		MarkNodesModified(MetaSound, ModifiedNodeIDs);
		FinishGraphVertexEdit(MetaSound, MemberNodeID);
		return MakeValue(MoveTemp(DroppedEdges));
	}

	TValueOrError<FMetaSoundDataTypeChange, FString> SetGraphVariableDataType(
		UObject& MetaSound,
		FMetaSoundFrontendDocumentBuilder& DocBuilder,
		const FGuid& PageID,
		FName VariableName,
		FName DataTypeName)
	{
		TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(DocBuilder, PageID, UMetaSoundSettings::GetPageName(PageID), VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.StealError());
		}
		TValueOrError<void, FString> DataTypeCheck = CheckGraphMemberDataType(DataTypeName);
		if (DataTypeCheck.HasError())
		{
			return MakeError(DataTypeCheck.StealError());
		}

		FMetaSoundDataTypeChange Change;
		if (Found.GetValue()->TypeName == DataTypeName)
		{
			Change.Member = MakeVariableMember(*Found.GetValue());
			return MakeValue(MoveTemp(Change));
		}

		const FMetasoundFrontendVariable& OldVariable = *Found.GetValue();
		TSet<FGuid> ModifiedNodeIDs = { OldVariable.VariableNodeID };
		if (OldVariable.MutatorNodeID.IsValid())
		{
			ModifiedNodeIDs.Add(OldVariable.MutatorNodeID);
		}
		ModifiedNodeIDs.Append(OldVariable.AccessorNodeIDs);
		ModifiedNodeIDs.Append(OldVariable.DeferredAccessorNodeIDs);
		const TArray<FPageEdgeSnapshot> Snapshots = SnapshotPageEdges(DocBuilder, MakeArrayView(&PageID, 1));

		if (GEditor)
		{
			GEditor->ResetPreviewAudioComponent();
		}
		FAssetEditTransaction Transaction(MetaSound, FText::Format(LOCTEXT("SetGraphVariableDataType", "Set MetaSound Variable '{0}' DataType"), FText::FromName(VariableName)));
		MetaSound.Modify();
		if (!DocBuilder.SetGraphVariableDataType(VariableName, DataTypeName, &PageID))
		{
			Transaction.Cancel();
			return MakeError(FString::Printf(TEXT("The document refused data type '%s' for variable '%s'"), *DataTypeName.ToString(), *VariableName.ToString()));
		}

		const FMetasoundFrontendVariable& Variable = *DocBuilder.FindGraphVariable(VariableName, &PageID);
		Change.DroppedEdges = FindDroppedEdges(DocBuilder, Snapshots, ModifiedNodeIDs);
		Change.Member = MakeVariableMember(Variable);
		MarkNodesModified(MetaSound, ModifiedNodeIDs);
		FinishGraphVertexEdit(MetaSound, Variable.ID);
		return MakeValue(MoveTemp(Change));
	}
}

namespace AssetOps = UE::Audio::MetaSoundEditorSubsystemAsset::Private;
using UE::Audio::MetaSoundEditorScripting::ValueOrRaise;

UMetaSoundSource* UMetaSoundEditorSubsystem::CreateMetaSoundSource(const FString& PackagePath, const FString& AssetName)
{
	using namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private;

	const TCHAR* FunctionName = TEXT("CreateMetaSoundSource");
	FString InternalPackagePath;
	if (!CheckCanCreateAssetClass(FunctionName, UMetaSoundSource::StaticClass()) || !CheckCanCreateAsset(FunctionName, PackagePath, AssetName, InternalPackagePath))
	{
		return nullptr;
	}
	const TValueOrError<UObject*, FString> Created = CreateMetaSound(*NewObject<UMetaSoundSourceFactory>(), TEXT("MetaSound Source"), InternalPackagePath, AssetName);
	if (Created.HasError())
	{
		RaiseError(FunctionName, Created.GetError());
		return nullptr;
	}
	return CastChecked<UMetaSoundSource>(Created.GetValue());
}

UMetaSoundPatch* UMetaSoundEditorSubsystem::CreateMetaSoundPatch(const FString& PackagePath, const FString& AssetName)
{
	using namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private;

	const TCHAR* FunctionName = TEXT("CreateMetaSoundPatch");
	FString InternalPackagePath;
	if (!CheckCanCreateAssetClass(FunctionName, UMetaSoundPatch::StaticClass()) || !CheckCanCreateAsset(FunctionName, PackagePath, AssetName, InternalPackagePath))
	{
		return nullptr;
	}
	const TValueOrError<UObject*, FString> Created = CreateMetaSound(*NewObject<UMetaSoundFactory>(), TEXT("MetaSound Patch"), InternalPackagePath, AssetName);
	if (Created.HasError())
	{
		RaiseError(FunctionName, Created.GetError());
		return nullptr;
	}
	return CastChecked<UMetaSoundPatch>(Created.GetValue());
}

bool UMetaSoundEditorSubsystem::IsRestrictedMode()
{
	return FModuleManager::GetModuleChecked<Metasound::Editor::IMetasoundEditorModule>(Metasound::Editor::IMetasoundEditorModule::ModuleName).IsRestrictedMode();
}

namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private
{
	TValueOrError<void, FString> CheckCreatePresetParent(UObject* Parent)
	{
		if (!Parent)
		{
			return MakeError(TEXT("Parent must not be None"));
		}
		TValueOrError<void, FString> ParentCheck = CheckPresetParent(*Parent);
		if (ParentCheck.HasError())
		{
			return ParentCheck;
		}
		return CheckReadAccess(*Parent);
	}

	TValueOrError<UObject*, FString> CreatePresetAsset(UObject& Parent, const FString& InternalPackagePath, const FString& AssetName)
	{
		TValueOrError<void, FString> RestrictedCheck = CheckPresetParentInRestrictedMode(Parent);
		if (RestrictedCheck.HasError())
		{
			return MakeError(RestrictedCheck.StealError());
		}
		return DuplicateOrCreatePreset(Parent, InternalPackagePath, AssetName);
	}
}

UObject* UMetaSoundEditorSubsystem::CreateMetaSoundPreset(const FString& PackagePath, const FString& AssetName, UObject* Parent)
{
	using namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private;

	const TCHAR* FunctionName = TEXT("CreateMetaSoundPreset");
	TValueOrError<void, FString> ParentCheck = CheckCreatePresetParent(Parent);
	if (ParentCheck.HasError())
	{
		RaiseError(FunctionName, ParentCheck.GetError());
		return nullptr;
	}
	FString InternalPackagePath;
	if (!CheckCanCreateAssetClass(FunctionName, Parent->GetClass()) || !CheckCanCreateAsset(FunctionName, PackagePath, AssetName, InternalPackagePath))
	{
		return nullptr;
	}
	return ValueOrRaise(FunctionName, CreatePresetAsset(*Parent, InternalPackagePath, AssetName));
}

namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private
{
	TValueOrError<TArray<FMetaSoundGraphMember>, FString> GetGraphInputs(UObject* MetaSound)
	{
		TArray<FMetaSoundGraphMember> Members;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const FMetasoundFrontendDocument& Document = Builder->GetConstBuilder().GetConstDocumentChecked();
		for (const FMetasoundFrontendClassInput& Input : Document.RootGraph.GetDefaultInterface().Inputs)
		{
			FMetaSoundGraphMember& Member = Members.Add_GetRef(MakeMember(Document, Input, EMetasoundFrontendClassType::Input));
			Member.bOverridesDefault = OverridesDefault(Builder->GetConstBuilder(), Input);
		}
		return MakeValue(MoveTemp(Members));
	}

	TValueOrError<TArray<FMetaSoundGraphMember>, FString> GetGraphOutputs(UObject* MetaSound)
	{
		TArray<FMetaSoundGraphMember> Members;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const FMetasoundFrontendDocument& Document = Builder->GetConstBuilder().GetConstDocumentChecked();
		for (const FMetasoundFrontendClassOutput& Output : Document.RootGraph.GetDefaultInterface().Outputs)
		{
			Members.Add(MakeMember(Document, Output, EMetasoundFrontendClassType::Output));
		}
		return MakeValue(MoveTemp(Members));
	}

	TValueOrError<TArray<FMetaSoundGraphMember>, FString> GetGraphVariables(UObject* MetaSound, FName PageName)
	{
		TArray<FMetaSoundGraphMember> Members;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetConstBuilder();
		TValueOrError<const FMetaSoundPageSettings*, FString> FoundPageSettings = FindGraphPageSettings(DocBuilder, PageName);
		if (FoundPageSettings.HasError())
		{
			return MakeError(FoundPageSettings.StealError());
		}
		const FMetaSoundPageSettings* PageSettings = FoundPageSettings.GetValue();

		Algo::Transform(DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(PageSettings->UniqueId).Variables, Members, &MakeVariableMember);
		return MakeValue(MoveTemp(Members));
	}

	TValueOrError<FMetaSoundGraphMember, FString> CreateGraphInput(UObject* MetaSound, FName InputName, FName DataTypeName, bool bIsConstructorInput)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return CreateGraphVertex(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, DataTypeName, bIsConstructorInput);
	}

	TValueOrError<FMetaSoundGraphMember, FString> CreateGraphOutput(UObject* MetaSound, FName OutputName, FName DataTypeName, bool bIsConstructorOutput)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return CreateGraphVertex(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, DataTypeName, bIsConstructorOutput);
	}

	TValueOrError<void, FString> RemoveGraphInput(UObject* MetaSound, FName InputName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return RemoveGraphVertex(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName);
	}

	TValueOrError<void, FString> RemoveGraphOutput(UObject* MetaSound, FName OutputName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return RemoveGraphVertex(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName);
	}

	TValueOrError<FMetaSoundGraphMember, FString> CreateGraphVariable(UObject* MetaSound, FName PageName, FName VariableName, FName DataTypeName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return CreatePageVariable(*MetaSound, Page.Builder->GetBuilder(), Page.PageID, VariableName, DataTypeName);
	}

	TValueOrError<void, FString> RemoveGraphVariable(UObject* MetaSound, FName PageName, FName VariableName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return RemovePageVariable(*MetaSound, Page.Builder->GetBuilder(), Page.PageID, PageName, VariableName);
	}

	TValueOrError<void, FString> SetGraphVariableName(UObject* MetaSound, FName PageName, FName VariableName, FName NewName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(DocBuilder, Page.PageID, PageName, VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetasoundFrontendVariable& Variable = *Found.GetValue();
		if (Variable.Name.IsEqual(NewName, ENameCase::CaseSensitive))
		{
			return MakeValue();
		}
		const FMetasoundFrontendGraph& Graph = DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(Page.PageID);
		const TValueOrError<void, FString> NameCheck = CheckVariableName(Graph, Variable.ID, NewName, TEXT("NewName"));
		if (NameCheck.HasError())
		{
			return MakeError(NameCheck.GetError());
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphVariableName", "Rename MetaSound Variable '{0}' to '{1}'"),
			FText::FromName(VariableName), FText::FromName(NewName)));
		MetaSound->Modify();
		DocBuilder.SetGraphVariableName(VariableName, NewName, &Page.PageID);
		return MakeValue();
	}

	TValueOrError<FString, FString> GetGraphVariableDefault(UObject* MetaSound, FName PageName, FName VariableName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Read);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(Page.Builder->GetConstBuilder(), Page.PageID, PageName, VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		return MakeValue(Metasound::Editor::FormatDefaultValue(Found.GetValue()->TypeName, Found.GetValue()->Literal));
	}

	TValueOrError<void, FString> SetGraphVariableDefault(UObject* MetaSound, FName PageName, FName VariableName, const FString& Value)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(DocBuilder, Page.PageID, PageName, VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FName DataType = Found.GetValue()->TypeName;
		const FGuid VariableID = Found.GetValue()->ID;
		const FGuid MutatorNodeID = Found.GetValue()->MutatorNodeID;
		TValueOrError<void, FString> ValueCheck = CheckTypeTakesValue(FString::Printf(TEXT("Variable '%s'"), *VariableName.ToString()), DataType, Value);
		if (ValueCheck.HasError())
		{
			return MakeError(ValueCheck.StealError());
		}
		FMetasoundFrontendLiteral Literal;
		FString ParseError;
		if (!Metasound::Editor::TryParseLiteralValue(Value, DataType, Literal, ParseError))
		{
			return MakeError(FString::Printf(TEXT("'%s' can't be the default of variable '%s', a %s variable: %s"),
				*Value, *VariableName.ToString(), *DataType.ToString(), *ParseError));
		}
		const Metasound::Frontend::IDataTypeRegistry& Registry = Metasound::Frontend::IDataTypeRegistry::Get();
		if (Literal.GetType() == EMetasoundFrontendLiteralType::None)
		{
			const Metasound::ELiteralType DesiredType = Registry.GetDesiredLiteralType(DataType);
			if (DesiredType == Metasound::ELiteralType::String)
			{
				Literal.Set(FString());
			}
			else if (DesiredType == Metasound::ELiteralType::UObjectProxy)
			{
				Literal.Set(static_cast<UObject*>(nullptr));
			}
			else if (Metasound::Editor::CanDataTypeHaveDefault(DataType))
			{
				return MakeError(FString::Printf(TEXT("Value is empty, which variable '%s', a %s variable, can't store"), *VariableName.ToString(), *DataType.ToString()));
			}
		}
		if (!Registry.IsLiteralTypeSupported(DataType, Literal.GetType()))
		{
			return MakeError(FString::Printf(TEXT("'%s' can't be the default of variable '%s', a %s variable"), *Value, *VariableName.ToString(), *DataType.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphVariableDefault", "Set MetaSound Variable '{0}' Default"), FText::FromName(VariableName)));
		MetaSound->Modify();
		DocBuilder.SetGraphVariableDefault(VariableName, Literal, &Page.PageID);
		SetOrClearSetNodeValue(DocBuilder, Page.PageID, MutatorNodeID, Literal);
		if (FMetasoundAssetBase* AssetBase = Metasound::IMetasoundUObjectRegistry::Get().GetObjectAsAssetBase(MetaSound))
		{
			AssetBase->GetModifyContext().AddMemberIDsModified({ VariableID });
		}
		if (DocBuilder.FindNode(MutatorNodeID, &Page.PageID))
		{
			MarkNodesModified(*MetaSound, { MutatorNodeID });
		}
		Metasound::Editor::FGraphBuilder::RegisterGraphWithFrontend(*MetaSound);
		return MakeValue();
	}

	TValueOrError<void, FString> SetGraphVariableDisplayName(UObject* MetaSound, FName PageName, FName VariableName, const FText& DisplayName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(DocBuilder, Page.PageID, PageName, VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (HasSameSourceText(Found.GetValue()->DisplayName, DisplayName))
		{
			return MakeValue();
		}

		FText LocalizedDisplayName = MakePackageLocalizedText(*MetaSound, DisplayName);
		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphVariableDisplayName", "Set MetaSound Variable '{0}' Display Name"), FText::FromName(VariableName)));
		MetaSound->Modify();
		DocBuilder.SetGraphVariableDisplayName(VariableName, MoveTemp(LocalizedDisplayName), &Page.PageID);
		return MakeValue();
	}

	TValueOrError<void, FString> SetGraphVariableDescription(UObject* MetaSound, FName PageName, FName VariableName, const FText& Description)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const TValueOrError<const FMetasoundFrontendVariable*, FString> Found = FindVariable(DocBuilder, Page.PageID, PageName, VariableName);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		if (HasSameSourceText(Found.GetValue()->Description, Description))
		{
			return MakeValue();
		}

		FText LocalizedDescription = MakePackageLocalizedText(*MetaSound, Description);
		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphVariableDescription", "Set MetaSound Variable '{0}' Description"), FText::FromName(VariableName)));
		MetaSound->Modify();
		DocBuilder.SetGraphVariableDescription(VariableName, MoveTemp(LocalizedDescription), &Page.PageID);
		return MakeValue();
	}

	TValueOrError<FMetaSoundDataTypeChange, FString> SetGraphVariableDataType(UObject* MetaSound, FName PageName, FName VariableName, FName DataTypeName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return SetGraphVariableDataType(*MetaSound, Page.Builder->GetBuilder(), Page.PageID, VariableName, DataTypeName);
	}
}

TArray<FMetaSoundGraphMember> UMetaSoundEditorSubsystem::GetGraphInputs(UObject* MetaSound)
{
	return ValueOrRaise(TEXT("GetGraphInputs"), AssetOps::GetGraphInputs(MetaSound));
}

TArray<FMetaSoundGraphMember> UMetaSoundEditorSubsystem::GetGraphOutputs(UObject* MetaSound)
{
	return ValueOrRaise(TEXT("GetGraphOutputs"), AssetOps::GetGraphOutputs(MetaSound));
}

TArray<FMetaSoundGraphMember> UMetaSoundEditorSubsystem::GetGraphVariables(UObject* MetaSound, FName PageName)
{
	return ValueOrRaise(TEXT("GetGraphVariables"), AssetOps::GetGraphVariables(MetaSound, PageName));
}

FMetaSoundGraphMember UMetaSoundEditorSubsystem::CreateGraphInput(UObject* MetaSound, FName InputName, FName DataTypeName, bool bIsConstructorInput)
{
	return ValueOrRaise(TEXT("CreateGraphInput"), AssetOps::CreateGraphInput(MetaSound, InputName, DataTypeName, bIsConstructorInput));
}

FMetaSoundGraphMember UMetaSoundEditorSubsystem::CreateGraphOutput(UObject* MetaSound, FName OutputName, FName DataTypeName, bool bIsConstructorOutput)
{
	return ValueOrRaise(TEXT("CreateGraphOutput"), AssetOps::CreateGraphOutput(MetaSound, OutputName, DataTypeName, bIsConstructorOutput));
}

void UMetaSoundEditorSubsystem::RemoveGraphInput(UObject* MetaSound, FName InputName)
{
	ValueOrRaise(TEXT("RemoveGraphInput"), AssetOps::RemoveGraphInput(MetaSound, InputName));
}

void UMetaSoundEditorSubsystem::RemoveGraphOutput(UObject* MetaSound, FName OutputName)
{
	ValueOrRaise(TEXT("RemoveGraphOutput"), AssetOps::RemoveGraphOutput(MetaSound, OutputName));
}

FMetaSoundGraphMember UMetaSoundEditorSubsystem::CreateGraphVariable(UObject* MetaSound, FName PageName, FName VariableName, FName DataTypeName)
{
	return ValueOrRaise(TEXT("CreateGraphVariable"), AssetOps::CreateGraphVariable(MetaSound, PageName, VariableName, DataTypeName));
}

void UMetaSoundEditorSubsystem::RemoveGraphVariable(UObject* MetaSound, FName PageName, FName VariableName)
{
	ValueOrRaise(TEXT("RemoveGraphVariable"), AssetOps::RemoveGraphVariable(MetaSound, PageName, VariableName));
}

void UMetaSoundEditorSubsystem::SetGraphVariableName(UObject* MetaSound, FName PageName, FName VariableName, FName NewName)
{
	ValueOrRaise(TEXT("SetGraphVariableName"), AssetOps::SetGraphVariableName(MetaSound, PageName, VariableName, NewName));
}

FString UMetaSoundEditorSubsystem::GetGraphVariableDefault(UObject* MetaSound, FName PageName, FName VariableName)
{
	return ValueOrRaise(TEXT("GetGraphVariableDefault"), AssetOps::GetGraphVariableDefault(MetaSound, PageName, VariableName));
}

void UMetaSoundEditorSubsystem::SetGraphVariableDefault(UObject* MetaSound, FName PageName, FName VariableName, const FString& Value)
{
	ValueOrRaise(TEXT("SetGraphVariableDefault"), AssetOps::SetGraphVariableDefault(MetaSound, PageName, VariableName, Value));
}

void UMetaSoundEditorSubsystem::SetGraphVariableDisplayName(UObject* MetaSound, FName PageName, FName VariableName, const FText& DisplayName)
{
	ValueOrRaise(TEXT("SetGraphVariableDisplayName"), AssetOps::SetGraphVariableDisplayName(MetaSound, PageName, VariableName, DisplayName));
}

void UMetaSoundEditorSubsystem::SetGraphVariableDescription(UObject* MetaSound, FName PageName, FName VariableName, const FText& Description)
{
	ValueOrRaise(TEXT("SetGraphVariableDescription"), AssetOps::SetGraphVariableDescription(MetaSound, PageName, VariableName, Description));
}

FMetaSoundDataTypeChange UMetaSoundEditorSubsystem::SetGraphVariableDataType(UObject* MetaSound, FName PageName, FName VariableName, FName DataTypeName)
{
	return ValueOrRaise(TEXT("SetGraphVariableDataType"), AssetOps::SetGraphVariableDataType(MetaSound, PageName, VariableName, DataTypeName));
}

namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private
{
	TValueOrError<TArray<FName>, FString> GetGraphPageNames(UObject* MetaSound)
	{
		TArray<FName> PageNames;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetConstBuilder();
		GetDefault<UMetaSoundSettings>()->IteratePageSettings([&DocBuilder, &PageNames](const FMetaSoundPageSettings& PageSettings)
		{
			if (DocBuilder.FindGraphPageIndex(PageSettings.UniqueId) != INDEX_NONE)
			{
				PageNames.Add(PageSettings.Name);
			}
		});
		return MakeValue(MoveTemp(PageNames));
	}

	TValueOrError<FMetaSoundAssetMetadata, FString> GetMetaSoundMetadata(UObject* MetaSound)
	{
		FMetaSoundAssetMetadata AssetMetadata;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const FMetasoundFrontendClassMetadata& ClassMetadata = Builder->GetConstBuilder().GetConstDocumentChecked().RootGraph.Metadata;
		AssetMetadata.DisplayName = ClassMetadata.GetDisplayName();
		AssetMetadata.Description = ClassMetadata.GetDescription();
		AssetMetadata.Author = ClassMetadata.GetAuthor();
		AssetMetadata.Keywords = ClassMetadata.GetKeywords();
		AssetMetadata.CategoryHierarchy = ClassMetadata.GetCategoryHierarchy();
		AssetMetadata.Version = ClassMetadata.GetVersion();
		for (EMetasoundFrontendClassAccessFlags Flag : TEnumRange<EMetasoundFrontendClassAccessFlags>())
		{
			if (EnumHasAllFlags(ClassMetadata.GetAccessFlags(), Flag))
			{
				AssetMetadata.AccessFlags.Add(Flag);
			}
		}
		return MakeValue(MoveTemp(AssetMetadata));
	}

	TValueOrError<void, FString> SetMetaSoundDisplayName(UObject* MetaSound, const FText& DisplayName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WriteMetadata);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		const FText& StoredDisplayName = DocBuilder.GetConstDocumentChecked().RootGraph.Metadata.GetDisplayName();
		if (HasSameSourceText(StoredDisplayName, DisplayName))
		{
			return MakeValue();
		}
		const FText NewDisplayName = MakePackageLocalizedText(*MetaSound, DisplayName);
		EditAssetMetadata(*MetaSound, DocBuilder, LOCTEXT("SetMetaSoundDisplayName", "Set MetaSound Display Name"),
			[&DocBuilder, &NewDisplayName]() { DocBuilder.SetDisplayName(NewDisplayName); });
		return MakeValue();
	}

	TValueOrError<void, FString> SetMetaSoundDescription(UObject* MetaSound, const FText& Description)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WriteMetadata);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		const FText& StoredDescription = DocBuilder.GetConstDocumentChecked().RootGraph.Metadata.GetDescription();
		if (HasSameSourceText(StoredDescription, Description))
		{
			return MakeValue();
		}
		const FText NewDescription = MakePackageLocalizedText(*MetaSound, Description);
		EditAssetMetadata(*MetaSound, DocBuilder, LOCTEXT("SetMetaSoundDescription", "Set MetaSound Description"),
			[&DocBuilder, &NewDescription]() { DocBuilder.SetDescription(NewDescription); });
		return MakeValue();
	}

	TValueOrError<void, FString> SetMetaSoundAuthor(UObject* MetaSound, const FString& Author)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WriteMetadata);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		if (DocBuilder.GetConstDocumentChecked().RootGraph.Metadata.GetAuthor() == Author)
		{
			return MakeValue();
		}
		EditAssetMetadata(*MetaSound, DocBuilder, LOCTEXT("SetMetaSoundAuthor", "Set MetaSound Author"),
			[&DocBuilder, &Author]() { DocBuilder.SetAuthor(Author); });
		return MakeValue();
	}

	TValueOrError<void, FString> SetMetaSoundKeywords(UObject* MetaSound, const TArray<FText>& Keywords)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WriteMetadata);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		const TArray<FText>& StoredKeywords = DocBuilder.GetConstDocumentChecked().RootGraph.Metadata.GetKeywords();
		if (AreTextsEqual(StoredKeywords, Keywords))
		{
			return MakeValue();
		}
		const TArray<FText> NewKeywords = MakePackageLocalizedTexts(*MetaSound, Keywords);
		EditAssetMetadata(*MetaSound, DocBuilder, LOCTEXT("SetMetaSoundKeywords", "Set MetaSound Keywords"),
			[&DocBuilder, &NewKeywords]() { DocBuilder.SetKeywords(NewKeywords); });
		return MakeValue();
	}

	TValueOrError<void, FString> SetMetaSoundCategoryHierarchy(UObject* MetaSound, const TArray<FText>& CategoryHierarchy)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WriteMetadata);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		const TArray<FText>& StoredCategoryHierarchy = DocBuilder.GetConstDocumentChecked().RootGraph.Metadata.GetCategoryHierarchy();
		if (AreTextsEqual(StoredCategoryHierarchy, CategoryHierarchy))
		{
			return MakeValue();
		}
		const TArray<FText> NewCategoryHierarchy = MakePackageLocalizedTexts(*MetaSound, CategoryHierarchy);
		EditAssetMetadata(*MetaSound, DocBuilder, LOCTEXT("SetMetaSoundCategoryHierarchy", "Set MetaSound Category Hierarchy"),
			[&DocBuilder, &NewCategoryHierarchy]() { DocBuilder.SetCategoryHierarchy(NewCategoryHierarchy); });
		return MakeValue();
	}

	TValueOrError<void, FString> SetMetaSoundAccessFlags(UObject* MetaSound, const TArray<EMetasoundFrontendClassAccessFlags>& AccessFlags)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WriteMetadata);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const EMetasoundFrontendClassAccessFlags ScriptFlags = GetScriptAccessFlags();
		EMetasoundFrontendClassAccessFlags RequestedFlags = EMetasoundFrontendClassAccessFlags::None;
		for (EMetasoundFrontendClassAccessFlags Flag : AccessFlags)
		{
			if (Flag == EMetasoundFrontendClassAccessFlags::None || !EnumHasAllFlags(ScriptFlags, Flag))
			{
				return MakeError(FString::Printf(TEXT("%s (%u) is not an access flag a script can set. Flags: %s"),
					*LexToString(Flag), static_cast<uint32>(Flag),
					*FString::JoinBy(TEnumRange<EMetasoundFrontendClassAccessFlags>(), TEXT(", "), [](EMetasoundFrontendClassAccessFlags ScriptFlag) { return LexToString(ScriptFlag); })));
			}
			RequestedFlags |= Flag;
		}
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		const EMetasoundFrontendClassAccessFlags StoredFlags = DocBuilder.GetAccessFlags();
		const EMetasoundFrontendClassAccessFlags NewFlags = (StoredFlags & ~ScriptFlags) | RequestedFlags;
		if (NewFlags == StoredFlags)
		{
			return MakeValue();
		}
		EditAssetMetadata(*MetaSound, DocBuilder, LOCTEXT("SetMetaSoundAccessFlags", "Set MetaSound Access Flags"),
			[&DocBuilder, NewFlags]()
			{
				DocBuilder.SetAccessFlags(NewFlags);
				DocBuilder.GetDocumentDelegates().OnDocumentMetadataChanged.Broadcast();
			});
		return MakeValue();
	}

	TValueOrError<TArray<FMetasoundFrontendVersion>, FString> GetMetaSoundInterfaces(UObject* MetaSound)
	{
		TArray<FMetasoundFrontendVersion> Interfaces;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		Interfaces = Builder->GetConstBuilder().GetConstDocumentChecked().Interfaces.Array();
		Interfaces.Sort([](const FMetasoundFrontendVersion& A, const FMetasoundFrontendVersion& B) { return A.Name.LexicalLess(B.Name); });
		return MakeValue(MoveTemp(Interfaces));
	}

	TValueOrError<void, FString> AddMetaSoundInterface(UObject* MetaSound, FName InterfaceName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return AddInterface(*MetaSound, Builder->GetBuilder(), InterfaceName);
	}

	TValueOrError<void, FString> RemoveMetaSoundInterface(UObject* MetaSound, FName InterfaceName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return RemoveInterface(*MetaSound, Builder->GetBuilder(), InterfaceName);
	}

	TValueOrError<EMetaSoundOutputAudioFormat, FString> GetMetaSoundOutputFormat(UObject* MetaSound)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const TValueOrError<UMetaSoundSource*, FString> Source = CastToSource(*MetaSound);
		if (Source.HasError())
		{
			return MakeError(Source.GetError());
		}
		return MakeValue(Source.GetValue()->OutputFormat);
	}

	TValueOrError<void, FString> SetMetaSoundOutputFormat(UObject* MetaSound, EMetaSoundOutputAudioFormat OutputFormat)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const TValueOrError<UMetaSoundSource*, FString> Source = CastToSource(*MetaSound);
		if (Source.HasError())
		{
			return MakeError(Source.GetError());
		}
		return SetOutputFormat(*Source.GetValue(), *Builder, OutputFormat);
	}

	TValueOrError<TArray<FMetaSoundGraphInputPageDefault>, FString> GetGraphInputPageDefaults(UObject* MetaSound, FName InputName)
	{
		TArray<FMetaSoundGraphInputPageDefault> Defaults;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		TValueOrError<const FMetasoundFrontendClassInput*, FString> FoundInput = FindGraphInput(Builder->GetConstBuilder(), InputName);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		const FMetasoundFrontendClassInput* Input = FoundInput.GetValue();

		GetDefault<UMetaSoundSettings>()->IteratePageSettings([Input, &Defaults](const FMetaSoundPageSettings& PageSettings)
		{
			if (const FMetasoundFrontendLiteral* Value = Input->FindConstDefault(PageSettings.UniqueId))
			{
				Defaults.Add(MakePageDefault(*Input, *Value, PageSettings.Name));
			}
		});
		return MakeValue(MoveTemp(Defaults));
	}

	TValueOrError<void, FString> SetGraphInputPageDefault(UObject* MetaSound, FName PageName, FName InputName, const FString& Value)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WritePresetInputDefault);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		TValueOrError<const FMetasoundFrontendClassInput*, FString> FoundInput = FindGraphInput(DocBuilder, InputName);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		const FMetasoundFrontendClassInput* Input = FoundInput.GetValue();
		TValueOrError<const FMetaSoundPageSettings*, FString> FoundPageSettings = FindPageSettings(PageName);
		if (FoundPageSettings.HasError())
		{
			return MakeError(FoundPageSettings.StealError());
		}
		const FMetaSoundPageSettings* PageSettings = FoundPageSettings.GetValue();
		if (DocBuilder.IsPreset())
		{
			const TValueOrError<const Metasound::Frontend::FPresetVertexMetadata*, FString> Overridable = FindOverridablePresetInput(DocBuilder, *Input);
			if (Overridable.HasError())
			{
				return MakeError(Overridable.GetError());
			}
		}
		TValueOrError<void, FString> ValueCheck = CheckTypeTakesValue(FString::Printf(TEXT("'%s'"), *InputName.ToString()), Input->TypeName, Value);
		if (ValueCheck.HasError())
		{
			return MakeError(ValueCheck.StealError());
		}
		FMetasoundFrontendLiteral Literal;
		FString ParseError;
		if (!Metasound::Editor::TryParseLiteralValue(Value, Input->TypeName, Literal, ParseError))
		{
			return MakeError(FString::Printf(TEXT("'%s' can't be the default of '%s', a %s input: %s"),
				*Value, *InputName.ToString(), *Input->TypeName.ToString(), *ParseError));
		}
		if (!Metasound::Frontend::IDataTypeRegistry::Get().IsLiteralTypeSupported(Input->TypeName, Literal.GetType()))
		{
			return MakeError(FString::Printf(TEXT("'%s' can't be the default of '%s': a %s input can't store an empty default"),
				*Value, *InputName.ToString(), *Input->TypeName.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetGraphInputPageDefault", "Set '{0}' Page '{1}' Default Value"),
			FText::FromName(InputName), FText::FromName(PageName)));
		MetaSound->Modify();
		DocBuilder.SetGraphInputDefault(InputName, Literal, &PageSettings->UniqueId);
		MarkGraphInputModified(*MetaSound, *Input);
		RegisterAfterGraphEdit(*MetaSound);
		return MakeValue();
	}

	TValueOrError<void, FString> RemoveGraphInputPageDefault(UObject* MetaSound, FName PageName, FName InputName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WritePresetInputDefault);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		TValueOrError<const FMetasoundFrontendClassInput*, FString> FoundInput = FindGraphInput(DocBuilder, InputName);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		const FMetasoundFrontendClassInput* Input = FoundInput.GetValue();
		TValueOrError<const FMetaSoundPageSettings*, FString> FoundPageSettings = FindPageSettings(PageName);
		if (FoundPageSettings.HasError())
		{
			return MakeError(FoundPageSettings.StealError());
		}
		const FMetaSoundPageSettings* PageSettings = FoundPageSettings.GetValue();
		if (PageSettings->UniqueId == Metasound::Frontend::DefaultPageID)
		{
			return MakeError(DocBuilder.IsPreset()
				? TEXT("The Default page's value is what other pages fall back to, so it can't be removed. Set it instead, or call SetGraphInputOverridesDefault with False to follow the parent's value")
				: TEXT("The Default page's value is what other pages fall back to, so it can't be removed. Set it instead"));
		}
		if (DocBuilder.IsPreset())
		{
			const TValueOrError<const Metasound::Frontend::FPresetVertexMetadata*, FString> Overridable = FindOverridablePresetInput(DocBuilder, *Input);
			if (Overridable.HasError())
			{
				return MakeError(Overridable.GetError());
			}
			if (!Overridable.GetValue()->bOverrideInheritedDefault)
			{
				return MakeError(FString::Printf(TEXT("'%s' follows the parent's value on every page. Call SetGraphInputOverridesDefault with True first"), *InputName.ToString()));
			}
		}
		if (!Input->FindConstDefault(PageSettings->UniqueId))
		{
			return MakeError(FString::Printf(TEXT("'%s' stores no default on page '%s'"), *InputName.ToString(), *PageName.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("RemoveGraphInputPageDefault", "Remove '{0}' Page '{1}' Default Value"),
			FText::FromName(InputName), FText::FromName(PageName)));
		MetaSound->Modify();
		DocBuilder.RemoveGraphInputDefault(InputName, PageSettings->UniqueId);
		MarkGraphInputModified(*MetaSound, *Input);
		RegisterAfterGraphEdit(*MetaSound);
		return MakeValue();
	}

	TValueOrError<void, FString> SetGraphInputOverridesDefault(UObject* MetaSound, FName InputName, bool bOverridesDefault)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::WritePresetInputDefault);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetPresetInputOverridesDefault(*MetaSound, Builder->GetBuilder(), InputName, bOverridesDefault);
	}

	TValueOrError<UObject*, FString> GetMetaSoundPresetParent(UObject* MetaSound)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		if (!Builder->GetConstBuilder().IsPreset())
		{
			return MakeValue(nullptr);
		}
		UObject* Parent = Builder->GetReferencedPresetAsset();
		if (!Parent)
		{
			return MakeError(MakeMissingParentError(*MetaSound));
		}
		TValueOrError<void, FString> ParentAccess = CheckReadAccess(*Parent);
		if (ParentAccess.HasError())
		{
			return MakeError(ParentAccess.StealError());
		}
		return MakeValue(Parent);
	}

	TValueOrError<void, FString> ConvertFromTemplate(UObject* MetaSound)
	{
		if (!MetaSound)
		{
			return MakeError(TEXT("MetaSound must not be None"));
		}
		if (!MetaSound->GetClass()->ImplementsInterface(UMetaSoundDocumentInterface::StaticClass()))
		{
			return MakeError(FString::Printf(TEXT("'%s' is a %s, not a MetaSound"), *ToDisplayPath(MetaSound), *MetaSound->GetClass()->GetName()));
		}
		if (!MetaSound->IsAsset())
		{
			return MakeError(FString::Printf(TEXT("'%s' is not an asset"), *MetaSound->GetPathName()));
		}
		TValueOrError<void, FString> AccessCheck = CheckWriteAccess(*MetaSound);
		if (AccessCheck.HasError())
		{
			return AccessCheck;
		}
		UMetaSoundBuilderBase& Builder = Metasound::Engine::FDocumentBuilderRegistry::GetChecked().FindOrBeginBuilding(*MetaSound);
		return Metasound::Editor::ConvertFromTemplate(Builder.GetBuilder());
	}
}

TArray<FName> UMetaSoundEditorSubsystem::GetGraphPageNames(UObject* MetaSound)
{
	return ValueOrRaise(TEXT("GetGraphPageNames"), AssetOps::GetGraphPageNames(MetaSound));
}

FMetaSoundAssetMetadata UMetaSoundEditorSubsystem::GetMetaSoundMetadata(UObject* MetaSound)
{
	return ValueOrRaise(TEXT("GetMetaSoundMetadata"), AssetOps::GetMetaSoundMetadata(MetaSound));
}

void UMetaSoundEditorSubsystem::SetMetaSoundDisplayName(UObject* MetaSound, const FText& DisplayName)
{
	ValueOrRaise(TEXT("SetMetaSoundDisplayName"), AssetOps::SetMetaSoundDisplayName(MetaSound, DisplayName));
}

void UMetaSoundEditorSubsystem::SetMetaSoundDescription(UObject* MetaSound, const FText& Description)
{
	ValueOrRaise(TEXT("SetMetaSoundDescription"), AssetOps::SetMetaSoundDescription(MetaSound, Description));
}

void UMetaSoundEditorSubsystem::SetMetaSoundAuthor(UObject* MetaSound, const FString& Author)
{
	ValueOrRaise(TEXT("SetMetaSoundAuthor"), AssetOps::SetMetaSoundAuthor(MetaSound, Author));
}

void UMetaSoundEditorSubsystem::SetMetaSoundKeywords(UObject* MetaSound, const TArray<FText>& Keywords)
{
	ValueOrRaise(TEXT("SetMetaSoundKeywords"), AssetOps::SetMetaSoundKeywords(MetaSound, Keywords));
}

void UMetaSoundEditorSubsystem::SetMetaSoundCategoryHierarchy(UObject* MetaSound, const TArray<FText>& CategoryHierarchy)
{
	ValueOrRaise(TEXT("SetMetaSoundCategoryHierarchy"), AssetOps::SetMetaSoundCategoryHierarchy(MetaSound, CategoryHierarchy));
}

void UMetaSoundEditorSubsystem::SetMetaSoundAccessFlags(UObject* MetaSound, const TArray<EMetasoundFrontendClassAccessFlags>& AccessFlags)
{
	ValueOrRaise(TEXT("SetMetaSoundAccessFlags"), AssetOps::SetMetaSoundAccessFlags(MetaSound, AccessFlags));
}

TArray<FMetasoundFrontendVersion> UMetaSoundEditorSubsystem::GetMetaSoundInterfaces(UObject* MetaSound)
{
	return ValueOrRaise(TEXT("GetMetaSoundInterfaces"), AssetOps::GetMetaSoundInterfaces(MetaSound));
}

void UMetaSoundEditorSubsystem::AddMetaSoundInterface(UObject* MetaSound, FName InterfaceName)
{
	ValueOrRaise(TEXT("AddMetaSoundInterface"), AssetOps::AddMetaSoundInterface(MetaSound, InterfaceName));
}

void UMetaSoundEditorSubsystem::RemoveMetaSoundInterface(UObject* MetaSound, FName InterfaceName)
{
	ValueOrRaise(TEXT("RemoveMetaSoundInterface"), AssetOps::RemoveMetaSoundInterface(MetaSound, InterfaceName));
}

EMetaSoundOutputAudioFormat UMetaSoundEditorSubsystem::GetMetaSoundOutputFormat(UObject* MetaSound)
{
	return ValueOrRaise(TEXT("GetMetaSoundOutputFormat"), AssetOps::GetMetaSoundOutputFormat(MetaSound));
}

void UMetaSoundEditorSubsystem::SetMetaSoundOutputFormat(UObject* MetaSound, EMetaSoundOutputAudioFormat OutputFormat)
{
	ValueOrRaise(TEXT("SetMetaSoundOutputFormat"), AssetOps::SetMetaSoundOutputFormat(MetaSound, OutputFormat));
}

TArray<FMetaSoundGraphInputPageDefault> UMetaSoundEditorSubsystem::GetGraphInputPageDefaults(UObject* MetaSound, FName InputName)
{
	return ValueOrRaise(TEXT("GetGraphInputPageDefaults"), AssetOps::GetGraphInputPageDefaults(MetaSound, InputName));
}

void UMetaSoundEditorSubsystem::SetGraphInputPageDefault(UObject* MetaSound, FName PageName, FName InputName, const FString& Value)
{
	ValueOrRaise(TEXT("SetGraphInputPageDefault"), AssetOps::SetGraphInputPageDefault(MetaSound, PageName, InputName, Value));
}

void UMetaSoundEditorSubsystem::RemoveGraphInputPageDefault(UObject* MetaSound, FName PageName, FName InputName)
{
	ValueOrRaise(TEXT("RemoveGraphInputPageDefault"), AssetOps::RemoveGraphInputPageDefault(MetaSound, PageName, InputName));
}

void UMetaSoundEditorSubsystem::SetGraphInputOverridesDefault(UObject* MetaSound, FName InputName, bool bOverridesDefault)
{
	ValueOrRaise(TEXT("SetGraphInputOverridesDefault"), AssetOps::SetGraphInputOverridesDefault(MetaSound, InputName, bOverridesDefault));
}

UObject* UMetaSoundEditorSubsystem::GetMetaSoundPresetParent(UObject* MetaSound)
{
	return ValueOrRaise(TEXT("GetMetaSoundPresetParent"), AssetOps::GetMetaSoundPresetParent(MetaSound));
}

void UMetaSoundEditorSubsystem::ConvertFromTemplate(UObject* MetaSound)
{
	ValueOrRaise(TEXT("ConvertFromTemplate"), AssetOps::ConvertFromTemplate(MetaSound));
}

namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private
{
	TValueOrError<FMetaSoundDataTypeChange, FString> SetGraphInputDataType(UObject* MetaSound, FName InputName, FName DataTypeName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexDataType(
			*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, DataTypeName);
	}

	TValueOrError<FMetaSoundDataTypeChange, FString> SetGraphOutputDataType(UObject* MetaSound, FName OutputName, FName DataTypeName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexDataType(
			*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, DataTypeName);
	}

	TValueOrError<void, FString> SetGraphInputName(UObject* MetaSound, FName InputName, FName NewName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexName(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, NewName);
	}

	TValueOrError<void, FString> SetGraphOutputName(UObject* MetaSound, FName OutputName, FName NewName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexName(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, NewName);
	}

	TValueOrError<TArray<FMetaSoundPageEdges>, FString> SetGraphInputIsConstructor(UObject* MetaSound, FName InputName, bool bIsConstructor)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexIsConstructor(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, bIsConstructor);
	}

	TValueOrError<TArray<FMetaSoundPageEdges>, FString> SetGraphOutputIsConstructor(UObject* MetaSound, FName OutputName, bool bIsConstructor)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexIsConstructor(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, bIsConstructor);
	}

	TValueOrError<void, FString> SetGraphInputDisplayName(UObject* MetaSound, FName InputName, const FText& DisplayName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexDisplayName(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, DisplayName);
	}

	TValueOrError<void, FString> SetGraphInputDescription(UObject* MetaSound, FName InputName, const FText& Description)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexDescription(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, Description);
	}

	TValueOrError<void, FString> SetGraphInputSortOrder(UObject* MetaSound, FName InputName, int32 SortOrder)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexSortOrder(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, SortOrder);
	}

	TValueOrError<void, FString> SetGraphInputAdvancedDisplay(UObject* MetaSound, FName InputName, bool bIsAdvancedDisplay)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexAdvancedDisplay(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Input, InputName, bIsAdvancedDisplay);
	}

	TValueOrError<TArray<FName>, FString> GetGraphInputWidgetNames(FName DataTypeName)
	{
		if (const TValueOrError<void, FString> TypeCheck = CheckGraphMemberDataType(DataTypeName); TypeCheck.HasError())
		{
			return MakeError(TypeCheck.GetError());
		}
		return MakeValue(ListInputWidgetNames(DataTypeName));
	}

	TValueOrError<FMetaSoundFloatSettings, FString> GetGraphInputFloatSettings(UObject* MetaSound, FName InputName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetConstBuilder();
		const TValueOrError<FMetadataInput, FString> Member = FindMetadataInput(*MetaSound, DocBuilder, InputName);
		if (Member.HasError())
		{
			return MakeError(Member.GetError());
		}
		return ReadFloatSettings(DocBuilder, Member.GetValue());
	}

	TValueOrError<void, FString> SetGraphInputFloatSettings(UObject* MetaSound, FName InputName, const FMetaSoundFloatSettings& Settings)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		const TValueOrError<FMetadataInput, FString> Member = FindMetadataInput(*MetaSound, DocBuilder, InputName);
		if (Member.HasError())
		{
			return MakeError(Member.GetError());
		}
		return SetFloatSettings(*MetaSound, DocBuilder, Member.GetValue(), Settings);
	}

	TValueOrError<FName, FString> GetGraphInputBoolWidget(UObject* MetaSound, FName InputName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		const FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetConstBuilder();
		const TValueOrError<FMetadataInput, FString> Member = FindMetadataInput(*MetaSound, DocBuilder, InputName);
		if (Member.HasError())
		{
			return MakeError(Member.GetError());
		}
		return GetBoolWidget(DocBuilder, Member.GetValue());
	}

	TValueOrError<void, FString> SetGraphInputBoolWidget(UObject* MetaSound, FName InputName, FName Widget)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		const TValueOrError<FMetadataInput, FString> Member = FindMetadataInput(*MetaSound, DocBuilder, InputName);
		if (Member.HasError())
		{
			return MakeError(Member.GetError());
		}
		return SetBoolWidget(*MetaSound, DocBuilder, Member.GetValue(), Widget);
	}

	TValueOrError<void, FString> SetGraphOutputDisplayName(UObject* MetaSound, FName OutputName, const FText& DisplayName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexDisplayName(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, DisplayName);
	}

	TValueOrError<void, FString> SetGraphOutputDescription(UObject* MetaSound, FName OutputName, const FText& Description)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexDescription(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, Description);
	}

	TValueOrError<void, FString> SetGraphOutputSortOrder(UObject* MetaSound, FName OutputName, int32 SortOrder)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexSortOrder(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, SortOrder);
	}

	TValueOrError<void, FString> SetGraphOutputAdvancedDisplay(UObject* MetaSound, FName OutputName, bool bIsAdvancedDisplay)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		return SetGraphVertexAdvancedDisplay(*MetaSound, Builder->GetBuilder(), EMetasoundFrontendClassType::Output, OutputName, bIsAdvancedDisplay);
	}

	TValueOrError<TArray<FMetaSoundGraphInputPageDefault>, FString> ResolveGraphInputDefaults(UObject* MetaSound, FName TargetPage, FName Platform)
	{
		TArray<FMetaSoundGraphInputPageDefault> Defaults;
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Read);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		const UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		TValueOrError<const FMetaSoundPageSettings*, FString> FoundTargetPageSettings = FindPageSettings(TargetPage);
		if (FoundTargetPageSettings.HasError())
		{
			return MakeError(FoundTargetPageSettings.StealError());
		}
		const FMetaSoundPageSettings* TargetPageSettings = FoundTargetPageSettings.GetValue();
		const TArray<FName> PlatformNames = UMetasoundEditorSettings::GetAuditionPlatformNames();
		if (!PlatformNames.Contains(Platform))
		{
			return MakeError(FString::Printf(TEXT("'%s' is not a platform the MetaSound page settings know. Platforms: %s"),
				*Platform.ToString(), *FString::JoinBy(PlatformNames, TEXT(", "), [](FName Name) { return Name.ToString(); })));
		}

		// The resolver behind the editor's input details, so a script reads what the details panel shows.
		const UMetasoundEditorSettings* EditorSettings = GetDefault<UMetasoundEditorSettings>();
		check(EditorSettings);
		for (const FMetasoundFrontendClassInput& Input : Builder->GetConstBuilder().GetConstDocumentChecked().RootGraph.GetDefaultInterface().Inputs)
		{
			const FGuid ResolvedPageID = EditorSettings->ResolveAuditionPage(Input, TargetPageSettings->UniqueId, Platform);
			if (const FMetasoundFrontendLiteral* Value = Input.FindConstDefault(ResolvedPageID))
			{
				Defaults.Add(MakePageDefault(Input, *Value, UMetaSoundSettings::GetPageName(ResolvedPageID)));
			}
		}
		return MakeValue(MoveTemp(Defaults));
	}

	TValueOrError<void, FString> AddGraphPage(UObject* MetaSound, FName PageName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		TValueOrError<const FMetaSoundPageSettings*, FString> FoundPageSettings = FindPageSettings(PageName);
		if (FoundPageSettings.HasError())
		{
			return MakeError(FoundPageSettings.StealError());
		}
		const FMetaSoundPageSettings* PageSettings = FoundPageSettings.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		if (DocBuilder.FindGraphPageIndex(PageSettings->UniqueId) != INDEX_NONE)
		{
			return MakeError(FString::Printf(TEXT("'%s' already has a graph for page '%s'"), *ToDisplayPath(MetaSound), *PageName.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("AddGraphPage", "Add MetaSound Page Graph '{0}'"), FText::FromName(PageName)));
		MetaSound->Modify();
		constexpr bool bDuplicateLastGraph = true;
		// Which page the editor builds is editor-session state, not the asset's.
		constexpr bool bSetAsBuildGraph = false;
		DocBuilder.AddGraphPage(PageSettings->UniqueId, bDuplicateLastGraph, bSetAsBuildGraph);
		return MakeValue();
	}

	TValueOrError<void, FString> RemoveGraphPage(UObject* MetaSound, FName PageName)
	{
		TValueOrError<UMetaSoundBuilderBase*, FString> FoundBuilder = FindAssetBuilder(MetaSound, EAssetAccess::Write);
		if (FoundBuilder.HasError())
		{
			return MakeError(FoundBuilder.StealError());
		}
		UMetaSoundBuilderBase* Builder = FoundBuilder.GetValue();
		TValueOrError<const FMetaSoundPageSettings*, FString> FoundPageSettings = FindPageSettings(PageName);
		if (FoundPageSettings.HasError())
		{
			return MakeError(FoundPageSettings.StealError());
		}
		const FMetaSoundPageSettings* PageSettings = FoundPageSettings.GetValue();
		if (PageSettings->UniqueId == Metasound::Frontend::DefaultPageID)
		{
			return MakeError(TEXT("The Default page's graph can't be removed"));
		}
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Builder->GetBuilder();
		if (DocBuilder.FindGraphPageIndex(PageSettings->UniqueId) == INDEX_NONE)
		{
			return MakeError(FString::Printf(TEXT("'%s' has no graph for page '%s'"), *ToDisplayPath(MetaSound), *PageName.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("RemoveGraphPage", "Remove MetaSound Page Graph '{0}'"), FText::FromName(PageName)));
		MetaSound->Modify();
		// Removing the build page moves the build page, which is transacted on the builder.
		Builder->Modify();
		DocBuilder.RemoveGraphPage(PageSettings->UniqueId);
		return MakeValue();
	}
}

FMetaSoundDataTypeChange UMetaSoundEditorSubsystem::SetGraphInputDataType(UObject* MetaSound, FName InputName, FName DataTypeName)
{
	return ValueOrRaise(TEXT("SetGraphInputDataType"), AssetOps::SetGraphInputDataType(MetaSound, InputName, DataTypeName));
}

FMetaSoundDataTypeChange UMetaSoundEditorSubsystem::SetGraphOutputDataType(UObject* MetaSound, FName OutputName, FName DataTypeName)
{
	return ValueOrRaise(TEXT("SetGraphOutputDataType"), AssetOps::SetGraphOutputDataType(MetaSound, OutputName, DataTypeName));
}

void UMetaSoundEditorSubsystem::SetGraphInputName(UObject* MetaSound, FName InputName, FName NewName)
{
	ValueOrRaise(TEXT("SetGraphInputName"), AssetOps::SetGraphInputName(MetaSound, InputName, NewName));
}

void UMetaSoundEditorSubsystem::SetGraphOutputName(UObject* MetaSound, FName OutputName, FName NewName)
{
	ValueOrRaise(TEXT("SetGraphOutputName"), AssetOps::SetGraphOutputName(MetaSound, OutputName, NewName));
}

TArray<FMetaSoundPageEdges> UMetaSoundEditorSubsystem::SetGraphInputIsConstructor(UObject* MetaSound, FName InputName, bool bIsConstructor)
{
	return ValueOrRaise(TEXT("SetGraphInputIsConstructor"), AssetOps::SetGraphInputIsConstructor(MetaSound, InputName, bIsConstructor));
}

TArray<FMetaSoundPageEdges> UMetaSoundEditorSubsystem::SetGraphOutputIsConstructor(UObject* MetaSound, FName OutputName, bool bIsConstructor)
{
	return ValueOrRaise(TEXT("SetGraphOutputIsConstructor"), AssetOps::SetGraphOutputIsConstructor(MetaSound, OutputName, bIsConstructor));
}

void UMetaSoundEditorSubsystem::SetGraphInputDisplayName(UObject* MetaSound, FName InputName, const FText& DisplayName)
{
	ValueOrRaise(TEXT("SetGraphInputDisplayName"), AssetOps::SetGraphInputDisplayName(MetaSound, InputName, DisplayName));
}

void UMetaSoundEditorSubsystem::SetGraphInputDescription(UObject* MetaSound, FName InputName, const FText& Description)
{
	ValueOrRaise(TEXT("SetGraphInputDescription"), AssetOps::SetGraphInputDescription(MetaSound, InputName, Description));
}

void UMetaSoundEditorSubsystem::SetGraphInputSortOrder(UObject* MetaSound, FName InputName, int32 SortOrder)
{
	ValueOrRaise(TEXT("SetGraphInputSortOrder"), AssetOps::SetGraphInputSortOrder(MetaSound, InputName, SortOrder));
}

void UMetaSoundEditorSubsystem::SetGraphInputAdvancedDisplay(UObject* MetaSound, FName InputName, bool bIsAdvancedDisplay)
{
	ValueOrRaise(TEXT("SetGraphInputAdvancedDisplay"), AssetOps::SetGraphInputAdvancedDisplay(MetaSound, InputName, bIsAdvancedDisplay));
}

TArray<FName> UMetaSoundEditorSubsystem::GetGraphInputWidgetNames(FName DataTypeName)
{
	return ValueOrRaise(TEXT("GetGraphInputWidgetNames"), AssetOps::GetGraphInputWidgetNames(DataTypeName));
}

TArray<FName> UMetaSoundEditorSubsystem::GetWidgetUnitNames()
{

	return AssetOps::ListScriptEnumNames(AssetOps::GetFloatWidgetUnitNames());
}

FMetaSoundFloatSettings UMetaSoundEditorSubsystem::GetGraphInputFloatSettings(UObject* MetaSound, FName InputName)
{
	return ValueOrRaise(TEXT("GetGraphInputFloatSettings"), AssetOps::GetGraphInputFloatSettings(MetaSound, InputName));
}

void UMetaSoundEditorSubsystem::SetGraphInputFloatSettings(UObject* MetaSound, FName InputName, const FMetaSoundFloatSettings& Settings)
{
	ValueOrRaise(TEXT("SetGraphInputFloatSettings"), AssetOps::SetGraphInputFloatSettings(MetaSound, InputName, Settings));
}

FName UMetaSoundEditorSubsystem::GetGraphInputBoolWidget(UObject* MetaSound, FName InputName)
{
	return ValueOrRaise(TEXT("GetGraphInputBoolWidget"), AssetOps::GetGraphInputBoolWidget(MetaSound, InputName));
}

void UMetaSoundEditorSubsystem::SetGraphInputBoolWidget(UObject* MetaSound, FName InputName, FName Widget)
{
	ValueOrRaise(TEXT("SetGraphInputBoolWidget"), AssetOps::SetGraphInputBoolWidget(MetaSound, InputName, Widget));
}

void UMetaSoundEditorSubsystem::SetGraphOutputDisplayName(UObject* MetaSound, FName OutputName, const FText& DisplayName)
{
	ValueOrRaise(TEXT("SetGraphOutputDisplayName"), AssetOps::SetGraphOutputDisplayName(MetaSound, OutputName, DisplayName));
}

void UMetaSoundEditorSubsystem::SetGraphOutputDescription(UObject* MetaSound, FName OutputName, const FText& Description)
{
	ValueOrRaise(TEXT("SetGraphOutputDescription"), AssetOps::SetGraphOutputDescription(MetaSound, OutputName, Description));
}

void UMetaSoundEditorSubsystem::SetGraphOutputSortOrder(UObject* MetaSound, FName OutputName, int32 SortOrder)
{
	ValueOrRaise(TEXT("SetGraphOutputSortOrder"), AssetOps::SetGraphOutputSortOrder(MetaSound, OutputName, SortOrder));
}

void UMetaSoundEditorSubsystem::SetGraphOutputAdvancedDisplay(UObject* MetaSound, FName OutputName, bool bIsAdvancedDisplay)
{
	ValueOrRaise(TEXT("SetGraphOutputAdvancedDisplay"), AssetOps::SetGraphOutputAdvancedDisplay(MetaSound, OutputName, bIsAdvancedDisplay));
}

TArray<FMetaSoundGraphInputPageDefault> UMetaSoundEditorSubsystem::ResolveGraphInputDefaults(UObject* MetaSound, FName TargetPage, FName Platform)
{
	return ValueOrRaise(TEXT("ResolveGraphInputDefaults"), AssetOps::ResolveGraphInputDefaults(MetaSound, TargetPage, Platform));
}

void UMetaSoundEditorSubsystem::AddGraphPage(UObject* MetaSound, FName PageName)
{
	ValueOrRaise(TEXT("AddGraphPage"), AssetOps::AddGraphPage(MetaSound, PageName));
}

void UMetaSoundEditorSubsystem::RemoveGraphPage(UObject* MetaSound, FName PageName)
{
	ValueOrRaise(TEXT("RemoveGraphPage"), AssetOps::RemoveGraphPage(MetaSound, PageName));
}

void UMetaSoundEditorSubsystem::PlaceUnplacedNodes(UObject* MetaSound, FName PageName)
{

	ValueOrRaise(TEXT("PlaceUnplacedNodes"), AssetOps::LayOutPage(MetaSound, PageName, Metasound::Editor::EGraphLayoutMode::Unpositioned,
		LOCTEXT("PlaceUnplacedNodes", "Place MetaSound Nodes")));
}

void UMetaSoundEditorSubsystem::ArrangeMetaSound(UObject* MetaSound, FName PageName)
{

	ValueOrRaise(TEXT("ArrangeMetaSound"), AssetOps::LayOutPage(MetaSound, PageName, Metasound::Editor::EGraphLayoutMode::ArrangeAll,
		LOCTEXT("ArrangeMetaSound", "Arrange MetaSound Graph")));
}

namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private
{
	TValueOrError<TArray<FMetaSoundNodeInstance>, FString> GetNodes(UObject* MetaSound, FName PageName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Read);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const FNodeIndex Index(Page.Builder->GetConstBuilder(), Page.PageID);
		return MakeValue(TArray<FMetaSoundNodeInstance>(Index.GetNodes()));
	}

	TValueOrError<FMetaSoundNodeInstancePins, FString> GetNodePins(UObject* MetaSound, FName PageName, const FString& Node)
	{
		FMetaSoundNodeInstancePins Pins;
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Read);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetConstBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundResolved = Index.ResolveNode(Node);
		if (FoundResolved.HasError())
		{
			return MakeError(FoundResolved.StealError());
		}
		const FMetaSoundNodeInstance* Resolved = FoundResolved.GetValue();

		const FMetasoundFrontendNode* FrontendNode = DocBuilder.FindNode(Resolved->NodeID, &Page.PageID);
		check(FrontendNode);
		for (const FMetasoundFrontendVertex* Vertex : GetDisplayOrderPins(DocBuilder, *FrontendNode, Page.PageID, EGPD_Input))
		{
			Pins.Inputs.Add(MakePin(DocBuilder, *FrontendNode, *Vertex, Page.PageID, EGPD_Input));
		}
		for (const FMetasoundFrontendVertex* Vertex : GetDisplayOrderPins(DocBuilder, *FrontendNode, Page.PageID, EGPD_Output))
		{
			Pins.Outputs.Add(MakePin(DocBuilder, *FrontendNode, *Vertex, Page.PageID, EGPD_Output));
		}
		return MakeValue(MoveTemp(Pins));
	}

	TValueOrError<TArray<FMetaSoundGraphEdge>, FString> GetEdges(UObject* MetaSound, FName PageName)
	{
		TArray<FMetaSoundGraphEdge> Edges;
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Read);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetConstBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		const FMetasoundFrontendGraph& Graph = DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(Page.PageID);

		Edges.Reserve(Graph.Edges.Num());
		for (const FMetasoundFrontendEdge& FrontendEdge : Graph.Edges)
		{
			Edges.Add(MakeGraphEdge(DocBuilder, Index, Page.PageID, FrontendEdge));
		}
		return MakeValue(MoveTemp(Edges));
	}

	TValueOrError<FMetaSoundNodeInstance, FString> AddNode(UObject* MetaSound, FName PageName, const FMetasoundFrontendClassName& ClassName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();

		// The add menu's gate: a script reaches classes by name, so the menus hiding them isn't enough.
		const TOptional<FMetasoundFrontendClass> Class = UMetaSoundEditorSubsystem::GetConstChecked().FindOrRegisterHighestClass(ClassName);
		if (Class.IsSet() && AddingClassCausesLoop(*MetaSound, Class->Metadata))
		{
			return MakeError(FString::Printf(TEXT("A '%s' node would make '%s' reference itself"), *ClassName.ToString(), *ToDisplayPath(MetaSound)));
		}
		Metasound::Frontend::FMetaSoundClassInfo ClassInfo;
		const bool bCanAdd = Class.IsSet()
			&& Metasound::Frontend::ISearchEngine::Get().FindRegisteredClass(ClassName, Class->Metadata.GetVersion().Major, ClassInfo)
			&& Metasound::Editor::NodeClass::IsAddable(ClassInfo)
			&& Metasound::Frontend::IsNodeClassOffered(ClassInfo.AccessFlags);
		if (!bCanAdd)
		{
			return MakeError(FString::Printf(TEXT("No node class '%s' can be added. GetAllNodeClasses lists the classes; pick one with bIsAddable set"), *ClassName.ToString()));
		}

		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		FAssetEditTransaction Transaction(*MetaSound, FText::Format(LOCTEXT("AddNode", "Add MetaSound Node '{0}'"), FText::FromName(ClassName.Name)));
		MetaSound->Modify();
		const FMetasoundFrontendNode* NewNode = DocBuilder.AddNodeByClassName(ClassName, Class->Metadata.GetVersion().Major, FGuid::NewGuid(), &Page.PageID);
		if (!NewNode)
		{
			Transaction.CancelAfterPartialEdit();
			return MakeError(FString::Printf(TEXT("The document refused a '%s' node. The output log has the reason"), *ClassName.ToString()));
		}
		return MakeValue(PlaceAddedNode(*MetaSound, DocBuilder, Page.PageID, NewNode->GetID()));
	}

	TValueOrError<FMetaSoundNodeInstance, FString> AddGraphInputNode(UObject* MetaSound, FName PageName, FName InputName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		TValueOrError<const FMetasoundFrontendClassInput*, FString> FoundInput = FindGraphInput(DocBuilder, InputName);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		if (!DocBuilder.FindGraphInputNode(InputName, &Page.PageID))
		{
			return MakeError(FString::Printf(TEXT("Page '%s' has no node for graph input '%s'"), *PageName.ToString(), *InputName.ToString()));
		}

		FAssetEditTransaction Transaction(*MetaSound, FText::Format(LOCTEXT("AddGraphInputNode", "Add MetaSound Graph Input Node '{0}'"), FText::FromName(InputName)));
		MetaSound->Modify();
		const FMetasoundFrontendNode* TemplateNode = Metasound::Frontend::FInputNodeTemplate::CreateNode(DocBuilder, InputName, &Page.PageID);
		if (!TemplateNode)
		{
			Transaction.Cancel();
			return MakeError(FString::Printf(TEXT("The document refused a node for graph input '%s'. The output log has the reason"), *InputName.ToString()));
		}
		const FGuid TemplateNodeID = TemplateNode->GetID();
		DocBuilder.RemoveNodeLocation(TemplateNodeID, nullptr, &Page.PageID);
		return MakeValue(PlaceAddedNode(*MetaSound, DocBuilder, Page.PageID, TemplateNodeID));
	}

	TValueOrError<FMetaSoundNodeInstance, FString> AddGraphOutputNode(UObject* MetaSound, FName PageName, FName OutputName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return PlaceGraphOutputNode(*MetaSound, Page.Builder->GetBuilder(), Page.PageID, PageName, OutputName);
	}

	TValueOrError<void, FString> RemoveGraphOutputNode(UObject* MetaSound, FName PageName, FName OutputName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return UnplaceGraphOutputNode(*MetaSound, Page.Builder->GetBuilder(), Page.PageID, PageName, OutputName);
	}

	TValueOrError<void, FString> RemoveNode(UObject* MetaSound, FName PageName, const FString& Node)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundResolved = Index.ResolveNode(Node);
		if (FoundResolved.HasError())
		{
			return MakeError(FoundResolved.StealError());
		}
		const FMetaSoundNodeInstance* Resolved = FoundResolved.GetValue();
		const FMetasoundFrontendNode* FrontendNode = DocBuilder.FindNode(Resolved->NodeID, &Page.PageID);
		check(FrontendNode);
		if (const FMetasoundFrontendClass* Class = DocBuilder.FindDependency(FrontendNode->ClassID))
		{
			switch (Class->Metadata.GetType())
			{
				case EMetasoundFrontendClassType::Input:
					return MakeError(FString::Printf(TEXT("'%s' is the node of graph member '%s'. Remove the member instead"), *Resolved->Ref, *Resolved->MemberName.ToString()));
				case EMetasoundFrontendClassType::Output:
					return MakeError(FString::Printf(TEXT("'%s' is the node of graph output '%s'. Call RemoveGraphOutputNode to take it off the canvas, or RemoveGraphOutput to remove the output"),
						*Resolved->Ref, *Resolved->MemberName.ToString()));
				case EMetasoundFrontendClassType::Variable:
					return MakeError(FString::Printf(TEXT("'%s' holds the value of variable '%s'. Remove the variable instead"), *Resolved->Ref, *Resolved->MemberName.ToString()));
				default:
					break;
			}
		}

		const FGuid NodeID = Resolved->NodeID;
		// The builder marks only the removed node. Its neighbours would keep stale wires in an open editor.
		TSet<FGuid> ModifiedNodeIDs = { NodeID };
		AddNeighbourNodeIDs(DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(Page.PageID), ModifiedNodeIDs);

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("RemoveNode", "Remove MetaSound Node '{0}'"), FText::FromString(Resolved->Ref)));
		MetaSound->Modify();
		DocBuilder.RemoveNode(NodeID, &Page.PageID);
		FinishNodeEdit(*MetaSound, ModifiedNodeIDs);
		return MakeValue();
	}

	TValueOrError<TArray<FString>, FString> UpdateNodeClasses(UObject* MetaSound, FName PageName, const TArray<FString>& Nodes)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();

		TArray<FGuid> NodeIDs;
		NodeIDs.Reserve(Nodes.Num());
		const FNodeIndex Index(DocBuilder, Page.PageID);
		for (const FString& Node : Nodes)
		{
			TValueOrError<const FMetaSoundNodeInstance*, FString> FoundResolved = Index.ResolveNode(Node);
			if (FoundResolved.HasError())
			{
				return MakeError(FoundResolved.StealError());
			}
			const FMetaSoundNodeInstance* Resolved = FoundResolved.GetValue();
			NodeIDs.AddUnique(Resolved->NodeID);
		}

		FAssetEditTransaction Transaction(*MetaSound, LOCTEXT("UpdateNodeClasses", "Update MetaSound Node Classes"));
		MetaSound->Modify();
		const TArray<FGuid> UpdatedNodeIDs = Metasound::Editor::FGraphBuilder::UpdateNodeClasses(DocBuilder, NodeIDs, Page.PageID);
		if (UpdatedNodeIDs.IsEmpty())
		{
			Transaction.Cancel();
			return MakeValue(TArray<FString>());
		}
		RegisterAfterGraphEdit(*MetaSound);

		const FNodeIndex UpdatedIndex(DocBuilder, Page.PageID);
		TArray<FString> UpdatedRefs;
		UpdatedRefs.Reserve(UpdatedNodeIDs.Num());
		for (const FGuid& NodeID : UpdatedNodeIDs)
		{
			UpdatedRefs.Add(UpdatedIndex.GetRefOrID(NodeID));
		}
		return MakeValue(MoveTemp(UpdatedRefs));
	}

	TValueOrError<void, FString> MoveNode(UObject* MetaSound, FName PageName, const FString& Node, FVector2D Location)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundResolved = Index.ResolveNode(Node);
		if (FoundResolved.HasError())
		{
			return MakeError(FoundResolved.StealError());
		}
		const FMetaSoundNodeInstance* Resolved = FoundResolved.GetValue();
		const TValueOrError<FGuid, FString> LocationKey = FindCanvasLocationKey(DocBuilder, Page.PageID, PageName, *Resolved);
		if (LocationKey.HasError())
		{
			return MakeError(LocationKey.GetError());
		}
		const TValueOrError<void, FString> LocationCheck = CheckCanvasLocation(Location);
		if (LocationCheck.HasError())
		{
			return MakeError(LocationCheck.GetError());
		}
		if (Resolved->Location == Location)
		{
			return MakeValue();
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("MoveNode", "Move MetaSound Node '{0}'"), FText::FromString(Resolved->Ref)));
		MetaSound->Modify();
		DocBuilder.SetNodeLocation(Resolved->NodeID, Location, &LocationKey.GetValue(), &Page.PageID);
		MarkNodesModified(*MetaSound, { Resolved->NodeID });
		return MakeValue();
	}

	TValueOrError<void, FString> ConnectNodes(UObject* MetaSound, FName PageName, const FString& FromNode, FName FromPin, const FString& ToNode, FName ToPin)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundFrom = Index.ResolveNode(FromNode);
		if (FoundFrom.HasError())
		{
			return MakeError(FoundFrom.StealError());
		}
		const FMetaSoundNodeInstance* From = FoundFrom.GetValue();
		if (IsGraphInputNode(DocBuilder, Page.PageID, From->NodeID))
		{
			return MakeError(FString::Printf(TEXT("'%s' is the node of graph input '%s', which the editor doesn't draw. Call AddGraphInputNode and connect from the node it returns"),
				*From->Ref, *From->MemberName.ToString()));
		}
		TValueOrError<const FMetasoundFrontendVertex*, FString> FoundOutput = FindPin(TEXT("FromPin"), DocBuilder, *From, Page.PageID, FromPin, EGPD_Output);
		if (FoundOutput.HasError())
		{
			return MakeError(FoundOutput.StealError());
		}
		const FMetasoundFrontendVertex* Output = FoundOutput.GetValue();
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundTo = Index.ResolveNode(ToNode);
		if (FoundTo.HasError())
		{
			return MakeError(FoundTo.StealError());
		}
		const FMetaSoundNodeInstance* To = FoundTo.GetValue();
		TValueOrError<const FMetasoundFrontendVertex*, FString> FoundInput = FindPin(TEXT("ToPin"), DocBuilder, *To, Page.PageID, ToPin, EGPD_Input);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		const FMetasoundFrontendVertex* Input = FoundInput.GetValue();

		FMetasoundFrontendEdge Edge { From->NodeID, Output->VertexID, To->NodeID, Input->VertexID };
		const Metasound::Frontend::EInvalidEdgeReason InvalidReason = DocBuilder.IsValidEdge(Edge, &Page.PageID);
		TArray<Metasound::Frontend::FInferredVertexInfo> InferredVertexDataTypes;
		if (InvalidReason != Metasound::Frontend::EInvalidEdgeReason::None
			&& (DocBuilder.GetConnectability(Edge, &Page.PageID, &InferredVertexDataTypes).Connectable != Metasound::Frontend::FConnectability::EConnectable::Yes
				|| InferredVertexDataTypes.IsEmpty()))
		{
			return MakeError(FString::Printf(TEXT("Can't connect '%s' output '%s' (%s) to '%s' input '%s' (%s): %s"),
				*From->Ref, *Output->Name.ToString(), *Output->TypeName.ToString(), *To->Ref, *Input->Name.ToString(), *Input->TypeName.ToString(),
				*Metasound::Frontend::LexToString(InvalidReason)));
		}
		if (From->NodeID == To->NodeID)
		{
			return MakeError(FString::Printf(TEXT("'%s' can't feed its own input"), *From->Ref));
		}
		if (Metasound::Frontend::FGraphLinter::IsReachableDownstream(DocBuilder, To->NodeID, From->NodeID, &Page.PageID))
		{
			return MakeError(FString::Printf(TEXT("Connecting '%s' to '%s' would make a loop: '%s' already feeds '%s'"), *From->Ref, *To->Ref, *To->Ref, *From->Ref));
		}

		FAssetEditTransaction Transaction(*MetaSound, FText::Format(LOCTEXT("ConnectNodes", "Connect MetaSound Nodes '{0}' and '{1}'"), FText::FromString(From->Ref), FText::FromString(To->Ref)));
		MetaSound->Modify();
		TSet<FGuid> ModifiedNodeIDs = { From->NodeID, To->NodeID };
		const FMetasoundFrontendNode* ReplacedFromNode = nullptr;
		if (DocBuilder.FindNodeOutputConnectedToNodeInput(To->NodeID, Input->VertexID, &ReplacedFromNode, &Page.PageID) && ReplacedFromNode)
		{
			ModifiedNodeIDs.Add(ReplacedFromNode->GetID());
		}

		if (InferredVertexDataTypes.IsEmpty())
		{
			DocBuilder.RemoveEdgeToNodeInput(To->NodeID, Input->VertexID, &Page.PageID);
			DocBuilder.AddEdge(MoveTemp(Edge), &Page.PageID);
		}
		else
		{
			const FName OutputName = Output->Name;
			const FName InputName = Input->Name;
			TSet<FGuid> RetypedNodeIDs;
			Algo::Transform(InferredVertexDataTypes, RetypedNodeIDs, &Metasound::Frontend::FInferredVertexInfo::NodeID);
			TSet<FGuid> RelinkedNodeIDs = RetypedNodeIDs;
			AddNeighbourNodeIDs(DocBuilder.GetConstDocumentChecked().RootGraph.FindConstGraphChecked(Page.PageID), RelinkedNodeIDs);
			RelinkedNodeIDs.Append(ModifiedNodeIDs);

			UMetasoundEditorGraph* EditorGraph = Page.PageID == DocBuilder.GetBuildPageID()
				? Cast<UMetasoundEditorGraph>(DocBuilder.GetMetasoundAsset().GetGraph())
				: nullptr;
			TArray<UMetasoundEditorGraphNode*> EditorNodes;
			if (EditorGraph)
			{
				EditorGraph->Modify();
				EditorGraph->GetNodesOfClass(EditorNodes);
				EditorNodes.RemoveAllSwap([&RelinkedNodeIDs](const UMetasoundEditorGraphNode* EditorNode) { return !RelinkedNodeIDs.Contains(EditorNode->GetNodeID()); });
				for (UMetasoundEditorGraphNode* EditorNode : EditorNodes)
				{
					EditorNode->Modify();
				}
			}

			constexpr bool bReplaceExisting = true;
			PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
			const bool bAdded = DocBuilder.TryAddEdgeWithDataTypeInference(MoveTemp(Edge), bReplaceExisting, nullptr, &Page.PageID);
			PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
			if (!bAdded)
			{
				Transaction.Cancel();
				return MakeError(FString::Printf(TEXT("Can't set the data types that connect '%s' output '%s' to '%s' input '%s'. The output log has the reason"),
					*From->Ref, *OutputName.ToString(), *To->Ref, *InputName.ToString()));
			}

			if (EditorGraph)
			{
				for (UMetasoundEditorGraphNode* EditorNode : EditorNodes)
				{
					const FMetasoundFrontendNode* FrontendNode = RetypedNodeIDs.Contains(EditorNode->GetNodeID()) ? DocBuilder.FindNode(EditorNode->GetNodeID(), &Page.PageID) : nullptr;
					const FMetasoundFrontendClass* FrontendClass = FrontendNode ? DocBuilder.FindDependency(FrontendNode->ClassID) : nullptr;
					if (FrontendClass)
					{
						constexpr bool bRemoveUnusedPins = true;
						Metasound::Editor::FGraphBuilder::SynchronizeNodePins(DocBuilder, *EditorNode, *FrontendNode, *FrontendClass, bRemoveUnusedPins);
					}
				}
				Metasound::Editor::FGraphBuilder::SynchronizeConnections(DocBuilder, *EditorGraph);
			}
			ModifiedNodeIDs.Append(MoveTemp(RelinkedNodeIDs));
		}
		FinishNodeEdit(*MetaSound, ModifiedNodeIDs);
		return MakeValue();
	}

	TValueOrError<void, FString> DisconnectNodes(UObject* MetaSound, FName PageName, const FString& ToNode, FName ToPin)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundTo = Index.ResolveNode(ToNode);
		if (FoundTo.HasError())
		{
			return MakeError(FoundTo.StealError());
		}
		const FMetaSoundNodeInstance* To = FoundTo.GetValue();
		TValueOrError<const FMetasoundFrontendVertex*, FString> FoundInput = FindPin(TEXT("ToPin"), DocBuilder, *To, Page.PageID, ToPin, EGPD_Input);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		const FMetasoundFrontendVertex* Input = FoundInput.GetValue();
		const FMetasoundFrontendNode* FromNode = nullptr;
		if (!DocBuilder.FindNodeOutputConnectedToNodeInput(To->NodeID, Input->VertexID, &FromNode, &Page.PageID))
		{
			return MakeError(FString::Printf(TEXT("No edge connects '%s' input '%s'"), *To->Ref, *Input->Name.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("DisconnectNodes", "Disconnect MetaSound Node '{0}' Input '{1}'"), FText::FromString(To->Ref), FText::FromName(Input->Name)));
		MetaSound->Modify();
		TSet<FGuid> ModifiedNodeIDs = { To->NodeID };
		if (FromNode)
		{
			ModifiedNodeIDs.Add(FromNode->GetID());
		}
		DocBuilder.RemoveEdgeToNodeInput(To->NodeID, Input->VertexID, &Page.PageID);
		FinishNodeEdit(*MetaSound, ModifiedNodeIDs);
		return MakeValue();
	}

	TValueOrError<void, FString> SetNodeInputDefault(UObject* MetaSound, FName PageName, const FString& Node, FName PinName, const FString& Value)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundResolved = Index.ResolveNode(Node);
		if (FoundResolved.HasError())
		{
			return MakeError(FoundResolved.StealError());
		}
		const FMetaSoundNodeInstance* Resolved = FoundResolved.GetValue();
		TValueOrError<const FMetasoundFrontendVertex*, FString> FoundInput = FindPin(TEXT("PinName"), DocBuilder, *Resolved, Page.PageID, PinName, EGPD_Input);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		const FMetasoundFrontendVertex* Input = FoundInput.GetValue();
		TValueOrError<void, FString> ValueCheck = CheckTypeTakesValue(FString::Printf(TEXT("'%s' input '%s'"), *Resolved->Ref, *Input->Name.ToString()), Input->TypeName, Value);
		if (ValueCheck.HasError())
		{
			return ValueCheck;
		}
		FMetasoundFrontendLiteral Literal;
		FString ParseError;
		if (!Metasound::Editor::TryParseLiteralValue(Value, Input->TypeName, Literal, ParseError))
		{
			return MakeError(FString::Printf(TEXT("'%s' can't be the value of '%s' input '%s', a %s pin: %s"),
				*Value, *Resolved->Ref, *Input->Name.ToString(), *Input->TypeName.ToString(), *ParseError));
		}
		// The MetaSound editor can't edit an array value stored on a class node's input.
		FMetasoundFrontendLiteral TypeDefault;
		TypeDefault.SetFromLiteral(Metasound::Frontend::IDataTypeRegistry::Get().CreateDefaultLiteral(Input->TypeName));
		if (TypeDefault.IsArray() && !Value.IsEmpty() && Resolved->MemberName.IsNone())
		{
			const EMetasoundFrontendVertexAccessType AccessType = DocBuilder.GetNodeInputAccessType(Resolved->NodeID, Input->VertexID, &Page.PageID);
			const TCHAR* Alternative = AccessType == EMetasoundFrontendVertexAccessType::Value
				? TEXT("Connect a constructor graph input and set its default instead")
				: TEXT("Connect a graph variable's Get node and set the variable's default instead, or a graph input if gameplay should set the array");
			return MakeError(FString::Printf(TEXT("'%s' input '%s' takes an array value, which the MetaSound editor can't edit when stored on a node. %s. RemoveNodeInputDefault removes a stored value"),
				*Resolved->Ref, *Input->Name.ToString(), Alternative));
		}
		if (Literal.GetType() == EMetasoundFrontendLiteralType::None)
		{
			// The parser reads empty text as no value, which a String pin stores as the empty string.
			if (Metasound::Frontend::IDataTypeRegistry::Get().GetDesiredLiteralType(Input->TypeName) == Metasound::ELiteralType::String)
			{
				Literal.Set(FString());
			}
			else
			{
				return MakeError(FString::Printf(TEXT("Value is empty, which '%s' input '%s', a %s pin, can't store. RemoveNodeInputDefault removes a stored value"),
					*Resolved->Ref, *Input->Name.ToString(), *Input->TypeName.ToString()));
			}
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetNodeInputDefault", "Set MetaSound Node '{0}' Input '{1}' Value"), FText::FromString(Resolved->Ref), FText::FromName(Input->Name)));
		MetaSound->Modify();
		DocBuilder.SetNodeInputDefault(Resolved->NodeID, Input->VertexID, Literal, &Page.PageID);
		FinishNodeEdit(*MetaSound, { Resolved->NodeID });
		return MakeValue();
	}

	TValueOrError<void, FString> RemoveNodeInputDefault(UObject* MetaSound, FName PageName, const FString& Node, FName PinName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundResolved = Index.ResolveNode(Node);
		if (FoundResolved.HasError())
		{
			return MakeError(FoundResolved.StealError());
		}
		const FMetaSoundNodeInstance* Resolved = FoundResolved.GetValue();
		TValueOrError<const FMetasoundFrontendVertex*, FString> FoundInput = FindPin(TEXT("PinName"), DocBuilder, *Resolved, Page.PageID, PinName, EGPD_Input);
		if (FoundInput.HasError())
		{
			return MakeError(FoundInput.StealError());
		}
		const FMetasoundFrontendVertex* Input = FoundInput.GetValue();
		if (!FindStoredInputValue(DocBuilder, Resolved->NodeID, *Input, Page.PageID))
		{
			return MakeError(FString::Printf(TEXT("'%s' stores no value for input '%s'"), *Resolved->Ref, *Input->Name.ToString()));
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("RemoveNodeInputDefault", "Remove MetaSound Node '{0}' Input '{1}' Value"), FText::FromString(Resolved->Ref), FText::FromName(Input->Name)));
		MetaSound->Modify();
		DocBuilder.RemoveNodeInputDefault(Resolved->NodeID, Input->VertexID, &Page.PageID);
		FinishNodeEdit(*MetaSound, { Resolved->NodeID });
		return MakeValue();
	}

	TValueOrError<void, FString> SetNodeUnconnectedPinsHidden(UObject* MetaSound, FName PageName, const FString& Node, bool bUnconnectedPinsHidden)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		TValueOrError<const FMetaSoundNodeInstance*, FString> FoundResolved = Index.ResolveNode(Node);
		if (FoundResolved.HasError())
		{
			return MakeError(FoundResolved.StealError());
		}
		const FMetaSoundNodeInstance* Resolved = FoundResolved.GetValue();
		const FMetasoundFrontendNode* FrontendNode = DocBuilder.FindNode(Resolved->NodeID, &Page.PageID);
		check(FrontendNode);
		const FMetasoundFrontendClass* Class = DocBuilder.FindDependency(FrontendNode->ClassID);
		if (!Class || Class->Metadata.GetType() != EMetasoundFrontendClassType::External)
		{
			return MakeError(FString::Printf(TEXT("'%s' isn't a class node, so it has no Hide Unconnected Pins. Only nodes AddNode can add have it"), *Resolved->Ref));
		}
		if (FrontendNode->Style.bUnconnectedPinsHidden == bUnconnectedPinsHidden)
		{
			return MakeValue();
		}

		const FScopedTransaction Transaction(bUnconnectedPinsHidden
			? FText::Format(LOCTEXT("HideUnconnectedPins", "Hide MetaSound Node '{0}' Unconnected Pins"), FText::FromString(Resolved->Ref))
			: FText::Format(LOCTEXT("ShowUnconnectedPins", "Show MetaSound Node '{0}' Unconnected Pins"), FText::FromString(Resolved->Ref)));
		MetaSound->Modify();
		DocBuilder.SetNodeUnconnectedPinsHidden(Resolved->NodeID, bUnconnectedPinsHidden, &Page.PageID);
		UEdGraph* EditorGraph = DocBuilder.GetMetasoundAsset().GetGraph();
		if (EditorGraph && Page.PageID == DocBuilder.GetBuildPageID())
		{
			TArray<UMetasoundEditorGraphExternalNode*> EditorNodes;
			EditorGraph->GetNodesOfClass(EditorNodes);
			for (UMetasoundEditorGraphExternalNode* EditorNode : EditorNodes)
			{
				if (EditorNode->GetNodeID() != Resolved->NodeID)
				{
					continue;
				}
				EditorNode->Modify();
				if (bUnconnectedPinsHidden)
				{
					EditorNode->AdvancedPinDisplay = ENodeAdvancedPins::Hidden;
				}
				else if (!EditorNode->Pins.ContainsByPredicate([](const UEdGraphPin* Pin) { return Pin && Pin->bAdvancedView; }))
				{
					EditorNode->AdvancedPinDisplay = ENodeAdvancedPins::NoPins;
				}
			}
		}
		MarkNodesModified(*MetaSound, { Resolved->NodeID });
		return MakeValue();
	}

	TValueOrError<void, FString> SetNodeComment(UObject* MetaSound, FName PageName, const FString& Node, const FString& Comment)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		const TValueOrError<const FMetaSoundNodeInstance*, FString> Found = ResolveCommentableNode(DocBuilder, Page.PageID, Index, Node);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetaSoundNodeInstance* Resolved = Found.GetValue();
		const bool bCommentVisible = !Comment.IsEmpty();
		if (Resolved->Comment.Equals(Comment, ESearchCase::CaseSensitive) && Resolved->bCommentVisible == bCommentVisible)
		{
			return MakeValue();
		}

		const FScopedTransaction Transaction(FText::Format(LOCTEXT("SetNodeComment", "Set MetaSound Node '{0}' Comment"), FText::FromString(Resolved->Ref)));
		MetaSound->Modify();
		DocBuilder.SetNodeComment(Resolved->NodeID, FString(Comment), &Page.PageID);
		DocBuilder.SetNodeCommentVisible(Resolved->NodeID, bCommentVisible, &Page.PageID);
		MarkNodesModified(*MetaSound, { Resolved->NodeID });
		return MakeValue();
	}

	TValueOrError<void, FString> SetNodeCommentVisible(UObject* MetaSound, FName PageName, const FString& Node, bool bCommentVisible)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const FNodeIndex Index(DocBuilder, Page.PageID);
		const TValueOrError<const FMetaSoundNodeInstance*, FString> Found = ResolveCommentableNode(DocBuilder, Page.PageID, Index, Node);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}
		const FMetaSoundNodeInstance* Resolved = Found.GetValue();
		if (Resolved->bCommentVisible == bCommentVisible)
		{
			return MakeValue();
		}

		const FScopedTransaction Transaction(bCommentVisible
			? FText::Format(LOCTEXT("ShowNodeComment", "Show MetaSound Node '{0}' Comment"), FText::FromString(Resolved->Ref))
			: FText::Format(LOCTEXT("HideNodeComment", "Hide MetaSound Node '{0}' Comment"), FText::FromString(Resolved->Ref)));
		MetaSound->Modify();
		DocBuilder.SetNodeCommentVisible(Resolved->NodeID, bCommentVisible, &Page.PageID);
		MarkNodesModified(*MetaSound, { Resolved->NodeID });
		return MakeValue();
	}
}

TArray<FMetaSoundNodeInstance> UMetaSoundEditorSubsystem::GetNodes(UObject* MetaSound, FName PageName)
{
	return ValueOrRaise(TEXT("GetNodes"), AssetOps::GetNodes(MetaSound, PageName));
}

FMetaSoundNodeInstancePins UMetaSoundEditorSubsystem::GetNodePins(UObject* MetaSound, FName PageName, const FString& Node)
{
	return ValueOrRaise(TEXT("GetNodePins"), AssetOps::GetNodePins(MetaSound, PageName, Node));
}

TArray<FMetaSoundGraphEdge> UMetaSoundEditorSubsystem::GetEdges(UObject* MetaSound, FName PageName)
{
	return ValueOrRaise(TEXT("GetEdges"), AssetOps::GetEdges(MetaSound, PageName));
}

FMetaSoundNodeInstance UMetaSoundEditorSubsystem::AddNode(UObject* MetaSound, FName PageName, const FMetasoundFrontendClassName& ClassName)
{
	return ValueOrRaise(TEXT("AddNode"), AssetOps::AddNode(MetaSound, PageName, ClassName));
}

FMetaSoundNodeInstance UMetaSoundEditorSubsystem::AddVariableGetNode(UObject* MetaSound, FName PageName, FName VariableName)
{
	return ValueOrRaise(TEXT("AddVariableGetNode"), AssetOps::AddVariableNode(MetaSound, PageName, VariableName, EMetasoundFrontendClassType::VariableAccessor));
}

FMetaSoundNodeInstance UMetaSoundEditorSubsystem::AddVariableGetDelayedNode(UObject* MetaSound, FName PageName, FName VariableName)
{
	return ValueOrRaise(TEXT("AddVariableGetDelayedNode"), AssetOps::AddVariableNode(MetaSound, PageName, VariableName, EMetasoundFrontendClassType::VariableDeferredAccessor));
}

FMetaSoundNodeInstance UMetaSoundEditorSubsystem::AddVariableSetNode(UObject* MetaSound, FName PageName, FName VariableName)
{
	return ValueOrRaise(TEXT("AddVariableSetNode"), AssetOps::AddVariableNode(MetaSound, PageName, VariableName, EMetasoundFrontendClassType::VariableMutator));
}

FMetaSoundNodeInstance UMetaSoundEditorSubsystem::AddGraphInputNode(UObject* MetaSound, FName PageName, FName InputName)
{
	return ValueOrRaise(TEXT("AddGraphInputNode"), AssetOps::AddGraphInputNode(MetaSound, PageName, InputName));
}

FMetaSoundNodeInstance UMetaSoundEditorSubsystem::AddGraphOutputNode(UObject* MetaSound, FName PageName, FName OutputName)
{
	return ValueOrRaise(TEXT("AddGraphOutputNode"), AssetOps::AddGraphOutputNode(MetaSound, PageName, OutputName));
}

void UMetaSoundEditorSubsystem::RemoveGraphOutputNode(UObject* MetaSound, FName PageName, FName OutputName)
{
	ValueOrRaise(TEXT("RemoveGraphOutputNode"), AssetOps::RemoveGraphOutputNode(MetaSound, PageName, OutputName));
}

void UMetaSoundEditorSubsystem::RemoveNode(UObject* MetaSound, FName PageName, const FString& Node)
{
	ValueOrRaise(TEXT("RemoveNode"), AssetOps::RemoveNode(MetaSound, PageName, Node));
}

TArray<FString> UMetaSoundEditorSubsystem::UpdateNodeClasses(UObject* MetaSound, FName PageName, const TArray<FString>& Nodes)
{
	return ValueOrRaise(TEXT("UpdateNodeClasses"), AssetOps::UpdateNodeClasses(MetaSound, PageName, Nodes));
}

void UMetaSoundEditorSubsystem::MoveNode(UObject* MetaSound, FName PageName, const FString& Node, FVector2D Location)
{
	ValueOrRaise(TEXT("MoveNode"), AssetOps::MoveNode(MetaSound, PageName, Node, Location));
}

void UMetaSoundEditorSubsystem::ConnectNodes(UObject* MetaSound, FName PageName, const FString& FromNode, FName FromPin, const FString& ToNode, FName ToPin)
{
	ValueOrRaise(TEXT("ConnectNodes"), AssetOps::ConnectNodes(MetaSound, PageName, FromNode, FromPin, ToNode, ToPin));
}

void UMetaSoundEditorSubsystem::DisconnectNodes(UObject* MetaSound, FName PageName, const FString& ToNode, FName ToPin)
{
	ValueOrRaise(TEXT("DisconnectNodes"), AssetOps::DisconnectNodes(MetaSound, PageName, ToNode, ToPin));
}

void UMetaSoundEditorSubsystem::SetNodeInputDefault(UObject* MetaSound, FName PageName, const FString& Node, FName PinName, const FString& Value)
{
	ValueOrRaise(TEXT("SetNodeInputDefault"), AssetOps::SetNodeInputDefault(MetaSound, PageName, Node, PinName, Value));
}

void UMetaSoundEditorSubsystem::RemoveNodeInputDefault(UObject* MetaSound, FName PageName, const FString& Node, FName PinName)
{
	ValueOrRaise(TEXT("RemoveNodeInputDefault"), AssetOps::RemoveNodeInputDefault(MetaSound, PageName, Node, PinName));
}

void UMetaSoundEditorSubsystem::SetNodeUnconnectedPinsHidden(UObject* MetaSound, FName PageName, const FString& Node, bool bUnconnectedPinsHidden)
{
	ValueOrRaise(TEXT("SetNodeUnconnectedPinsHidden"), AssetOps::SetNodeUnconnectedPinsHidden(MetaSound, PageName, Node, bUnconnectedPinsHidden));
}

void UMetaSoundEditorSubsystem::SetNodeComment(UObject* MetaSound, FName PageName, const FString& Node, const FString& Comment)
{
	ValueOrRaise(TEXT("SetNodeComment"), AssetOps::SetNodeComment(MetaSound, PageName, Node, Comment));
}

void UMetaSoundEditorSubsystem::SetNodeCommentVisible(UObject* MetaSound, FName PageName, const FString& Node, bool bCommentVisible)
{
	ValueOrRaise(TEXT("SetNodeCommentVisible"), AssetOps::SetNodeCommentVisible(MetaSound, PageName, Node, bCommentVisible));
}

namespace UE::Audio::MetaSoundEditorSubsystemAsset::Private
{
	TValueOrError<TArray<FMetaSoundGraphComment>, FString> GetGraphComments(UObject* MetaSound, FName PageName)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Read);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const FMetasoundFrontendGraph& Graph = Page.Builder->GetConstBuilder().GetConstDocumentChecked().RootGraph.FindConstGraphChecked(Page.PageID);
		TArray<FMetaSoundGraphComment> Comments;
		Comments.Reserve(Graph.Style.Comments.Num());
		for (const TPair<FGuid, FMetaSoundFrontendGraphComment>& Pair : Graph.Style.Comments)
		{
			Comments.Add(MakeGraphComment(Pair.Key, Pair.Value));
		}
		Algo::SortBy(Comments, &FMetaSoundGraphComment::CommentID);
		return MakeValue(MoveTemp(Comments));
	}

	TValueOrError<FMetaSoundGraphComment, FString> AddGraphComment(UObject* MetaSound, FName PageName, const FString& Text, const FVector2D& Position, const FVector2D& Size)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const TValueOrError<void, FString> SizeCheck = CheckCommentSize(Size);
		if (SizeCheck.HasError())
		{
			return MakeError(SizeCheck.GetError());
		}

		const FScopedTransaction Transaction(LOCTEXT("AddGraphComment", "Add Comment to MetaSound Graph"));
		MetaSound->Modify();
		const FGuid CommentID = FGuid::NewGuid();
		FMetaSoundFrontendGraphComment& Comment = Page.Builder->GetBuilder().FindOrAddGraphComment(CommentID, &Page.PageID);
		UMetasoundEditorGraphCommentNode::ConvertToFrontendComment(*GetDefault<UMetasoundEditorGraphCommentNode>(), Comment);
		const UGraphEditorSettings* GraphEditorSettings = GetDefault<UGraphEditorSettings>();
		Comment.Color = GraphEditorSettings->DefaultCommentNodeTitleColor;
		Comment.MoveMode = GraphEditorSettings->DefaultCommentNodeMoveMode == ECommentBoxMode::GroupMovement
			? EMetaSoundFrontendGraphCommentMoveMode::GroupMovement
			: EMetaSoundFrontendGraphCommentMoveMode::NoGroupMovement;
		Comment.Comment = Text;
		Comment.Position = RoundToCanvasUnits(Position);
		Comment.Size = RoundToCanvasUnits(Size);
		MarkDocumentModified(*MetaSound);
		return MakeValue(MakeGraphComment(CommentID, Comment));
	}

	TValueOrError<void, FString> RemoveGraphComment(UObject* MetaSound, FName PageName, const FGuid& CommentID)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		FMetaSoundFrontendDocumentBuilder& DocBuilder = Page.Builder->GetBuilder();
		const TValueOrError<FMetaSoundFrontendGraphComment*, FString> Found = FindGraphComment(DocBuilder, Page.PageID, PageName, CommentID);
		if (Found.HasError())
		{
			return MakeError(Found.GetError());
		}

		const FScopedTransaction Transaction(LOCTEXT("RemoveGraphComment", "Remove Comment from MetaSound Graph"));
		MetaSound->Modify();
		DocBuilder.RemoveGraphComment(CommentID, &Page.PageID);
		return MakeValue();
	}

	TValueOrError<void, FString> SetGraphCommentText(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FString& Text)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return EditGraphComment(*MetaSound, Page, PageName, CommentID, LOCTEXT("SetGraphCommentText", "Set MetaSound Comment Text"),
			[&Text](const FMetaSoundFrontendGraphComment& Comment) { return Comment.Comment.Equals(Text, ESearchCase::CaseSensitive); },
			[&Text](FMetaSoundFrontendGraphComment& Comment) { Comment.Comment = Text; });
	}

	TValueOrError<void, FString> SetGraphCommentPosition(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FVector2D& Position)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const FIntVector2 Rounded = RoundToCanvasUnits(Position);
		return EditGraphComment(*MetaSound, Page, PageName, CommentID, LOCTEXT("SetGraphCommentPosition", "Move MetaSound Comment"),
			[&Rounded](const FMetaSoundFrontendGraphComment& Comment) { return Comment.Position == Rounded; },
			[&Rounded](FMetaSoundFrontendGraphComment& Comment) { Comment.Position = Rounded; });
	}

	TValueOrError<void, FString> SetGraphCommentSize(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FVector2D& Size)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const TValueOrError<void, FString> SizeCheck = CheckCommentSize(Size);
		if (SizeCheck.HasError())
		{
			return MakeError(SizeCheck.GetError());
		}
		const FIntVector2 Rounded = RoundToCanvasUnits(Size);
		return EditGraphComment(*MetaSound, Page, PageName, CommentID, LOCTEXT("SetGraphCommentSize", "Resize MetaSound Comment"),
			[&Rounded](const FMetaSoundFrontendGraphComment& Comment) { return Comment.Size == Rounded; },
			[&Rounded](FMetaSoundFrontendGraphComment& Comment) { Comment.Size = Rounded; });
	}

	TValueOrError<void, FString> SetGraphCommentColor(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FLinearColor& Color)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return EditGraphComment(*MetaSound, Page, PageName, CommentID, LOCTEXT("SetGraphCommentColor", "Set MetaSound Comment Color"),
			[&Color](const FMetaSoundFrontendGraphComment& Comment) { return Comment.Color == Color; },
			[&Color](FMetaSoundFrontendGraphComment& Comment) { Comment.Color = Color; });
	}

	TValueOrError<void, FString> SetGraphCommentFontSize(UObject* MetaSound, FName PageName, const FGuid& CommentID, int32 FontSize)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		constexpr int32 MinFontSize = 1;
		constexpr int32 MaxFontSize = 1000;
		if (FontSize < MinFontSize || FontSize > MaxFontSize)
		{
			return MakeError(FString::Printf(TEXT("FontSize %d is outside %d to %d"), FontSize, MinFontSize, MaxFontSize));
		}
		return EditGraphComment(*MetaSound, Page, PageName, CommentID, LOCTEXT("SetGraphCommentFontSize", "Set MetaSound Comment Font Size"),
			[FontSize](const FMetaSoundFrontendGraphComment& Comment) { return Comment.FontSize == FontSize; },
			[FontSize](FMetaSoundFrontendGraphComment& Comment) { Comment.FontSize = FontSize; });
	}

	TValueOrError<void, FString> SetGraphCommentGroupMovement(UObject* MetaSound, FName PageName, const FGuid& CommentID, bool bGroupMovement)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		const EMetaSoundFrontendGraphCommentMoveMode MoveMode = bGroupMovement
			? EMetaSoundFrontendGraphCommentMoveMode::GroupMovement
			: EMetaSoundFrontendGraphCommentMoveMode::NoGroupMovement;
		return EditGraphComment(*MetaSound, Page, PageName, CommentID, LOCTEXT("SetGraphCommentGroupMovement", "Set MetaSound Comment Move Mode"),
			[MoveMode](const FMetaSoundFrontendGraphComment& Comment) { return Comment.MoveMode == MoveMode; },
			[MoveMode](FMetaSoundFrontendGraphComment& Comment) { Comment.MoveMode = MoveMode; });
	}

	TValueOrError<void, FString> SetGraphCommentColorBubble(UObject* MetaSound, FName PageName, const FGuid& CommentID, bool bColorBubble)
	{
		TValueOrError<FPageAccess, FString> FoundPage = FindPage(MetaSound, PageName, EAssetAccess::Write);
		if (FoundPage.HasError())
		{
			return MakeError(FoundPage.StealError());
		}
		const FPageAccess Page = FoundPage.GetValue();
		return EditGraphComment(*MetaSound, Page, PageName, CommentID, LOCTEXT("SetGraphCommentColorBubble", "Set MetaSound Comment Color Bubble"),
			[bColorBubble](const FMetaSoundFrontendGraphComment& Comment) { return Comment.bColorBubble == bColorBubble; },
			[bColorBubble](FMetaSoundFrontendGraphComment& Comment) { Comment.bColorBubble = bColorBubble; });
	}
}

TArray<FMetaSoundGraphComment> UMetaSoundEditorSubsystem::GetGraphComments(UObject* MetaSound, FName PageName)
{
	return ValueOrRaise(TEXT("GetGraphComments"), AssetOps::GetGraphComments(MetaSound, PageName));
}

FMetaSoundGraphComment UMetaSoundEditorSubsystem::AddGraphComment(UObject* MetaSound, FName PageName, const FString& Text, const FVector2D& Position, const FVector2D& Size)
{
	return ValueOrRaise(TEXT("AddGraphComment"), AssetOps::AddGraphComment(MetaSound, PageName, Text, Position, Size));
}

void UMetaSoundEditorSubsystem::RemoveGraphComment(UObject* MetaSound, FName PageName, const FGuid& CommentID)
{
	ValueOrRaise(TEXT("RemoveGraphComment"), AssetOps::RemoveGraphComment(MetaSound, PageName, CommentID));
}

void UMetaSoundEditorSubsystem::SetGraphCommentText(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FString& Text)
{
	ValueOrRaise(TEXT("SetGraphCommentText"), AssetOps::SetGraphCommentText(MetaSound, PageName, CommentID, Text));
}

void UMetaSoundEditorSubsystem::SetGraphCommentPosition(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FVector2D& Position)
{
	ValueOrRaise(TEXT("SetGraphCommentPosition"), AssetOps::SetGraphCommentPosition(MetaSound, PageName, CommentID, Position));
}

void UMetaSoundEditorSubsystem::SetGraphCommentSize(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FVector2D& Size)
{
	ValueOrRaise(TEXT("SetGraphCommentSize"), AssetOps::SetGraphCommentSize(MetaSound, PageName, CommentID, Size));
}

void UMetaSoundEditorSubsystem::SetGraphCommentColor(UObject* MetaSound, FName PageName, const FGuid& CommentID, const FLinearColor& Color)
{
	ValueOrRaise(TEXT("SetGraphCommentColor"), AssetOps::SetGraphCommentColor(MetaSound, PageName, CommentID, Color));
}

void UMetaSoundEditorSubsystem::SetGraphCommentFontSize(UObject* MetaSound, FName PageName, const FGuid& CommentID, int32 FontSize)
{
	ValueOrRaise(TEXT("SetGraphCommentFontSize"), AssetOps::SetGraphCommentFontSize(MetaSound, PageName, CommentID, FontSize));
}

void UMetaSoundEditorSubsystem::SetGraphCommentGroupMovement(UObject* MetaSound, FName PageName, const FGuid& CommentID, bool bGroupMovement)
{
	ValueOrRaise(TEXT("SetGraphCommentGroupMovement"), AssetOps::SetGraphCommentGroupMovement(MetaSound, PageName, CommentID, bGroupMovement));
}

void UMetaSoundEditorSubsystem::SetGraphCommentColorBubble(UObject* MetaSound, FName PageName, const FGuid& CommentID, bool bColorBubble)
{
	ValueOrRaise(TEXT("SetGraphCommentColorBubble"), AssetOps::SetGraphCommentColorBubble(MetaSound, PageName, CommentID, bColorBubble));
}

#undef LOCTEXT_NAMESPACE
