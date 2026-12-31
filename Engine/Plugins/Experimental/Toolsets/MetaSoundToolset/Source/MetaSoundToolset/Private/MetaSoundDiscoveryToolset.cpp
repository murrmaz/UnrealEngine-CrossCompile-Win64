// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MetaSoundDiscoveryToolset.h"

#include "Algo/AnyOf.h"
#include "AsyncFunctionResult/AsyncFunctionResultUtils.h"
#include "Kismet/KismetSystemLibrary.h"
#include "MetaSoundToolsetLibrary.h"
#include "MetaSoundToolsetUtils.h"
#include "MetasoundEditorSubsystem.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "UObject/GarbageCollection.h"
#include "UObject/UObjectGlobals.h"

bool UMetaSoundDiscoveryToolset::IsToolsetHidden_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const
{
	// Every tool here serves placing nodes, which a restricted editor withholds.
	return Super::IsToolsetHidden_Implementation(Provider) || UE::MetaSoundToolset::IsRestrictedMode();
}

UMetaSoundNodeClassSearchAsyncResult* UMetaSoundDiscoveryToolset::FindNodeClasses(
	const FString& Pattern,
	const TArray<FString>& Inputs,
	const TArray<FString>& Outputs,
	bool bIncludeNonAddable,
	int32 MaxResults,
	int32 FirstResult,
	int32 MaxPerGroup)
{
	// Priming the node class search enumerates the asset registry by class and can start asset loads, so a
	// FIsSavingPackageIgnoreScope must not cover it.
	if (IsGarbageCollectingAndLockingUObjectHashTables())
	{
		// Creating an object asserts while garbage collection holds the object hash lock, so no error result
		// can be made here. Raise the error and return no result instead.
		UKismetSystemLibrary::RaiseScriptError(
			UE::ToolsetRegistry::MakeUnsafeReadError(TEXT("Node classes"), TEXT("searched")));
		return nullptr;
	}
	if (UE::IsSavingPackage())
	{
		return UE::AsyncFunctionResult::MakeErrorResult<UMetaSoundNodeClassSearchAsyncResult>(
			UE::ToolsetRegistry::MakeUnsafeReadError(TEXT("Node classes"), TEXT("searched")));
	}
	UE::MetaSoundToolset::NodeClassSearch::FSearchArgs Args;
	Args.Pattern = Pattern;
	Args.Inputs = Inputs;
	Args.Outputs = Outputs;
	Args.bIncludeNonAddable = bIncludeNonAddable;
	Args.MaxResults = MaxResults;
	Args.FirstResult = FirstResult;
	Args.MaxPerGroup = MaxPerGroup;
	return UE::MetaSoundToolset::NodeClassSearch::StartSearch(MoveTemp(Args));
}

FMetaSoundNodeClassPins UMetaSoundDiscoveryToolset::DescribeNodeClass(
	const FString& Namespace, const FString& Name, const FString& Variant)
{
	// Describing a class that is not registered yet loads its MetaSound asset.
	if (!UE::IsFindObjectAllowed())
	{
		UKismetSystemLibrary::RaiseScriptError(
			UE::ToolsetRegistry::MakeUnsafeReadError(TEXT("Node classes"), TEXT("described")));
		return {};
	}
	return UMetaSoundEditorSubsystem::DescribeNodeClass(
		FMetasoundFrontendClassName(FName(*Namespace), FName(*Name), FName(*Variant)));
}

TArray<FMetasoundFrontendVersion> UMetaSoundDiscoveryToolset::GetAllInterfaces()
{
	return UMetaSoundEditorSubsystem::GetAllInterfaces();
}

FMetaSoundInterfaceInfo UMetaSoundDiscoveryToolset::GetInterfaceInfo(const FString& InterfaceName)
{
	return UMetaSoundEditorSubsystem::GetInterfaceInfo(FName(*InterfaceName));
}

TArray<FMetaSoundDataTypeInfo> UMetaSoundDiscoveryToolset::FindGraphMemberDataTypes(const FString& Pattern)
{
	TArray<FString> Terms;
	Pattern.ParseIntoArrayWS(Terms);

	TArray<FMetaSoundDataTypeInfo> DataTypes = UMetaSoundEditorSubsystem::GetGraphMemberDataTypes();
	DataTypes.RemoveAll([&Terms](const FMetaSoundDataTypeInfo& Info)
	{
		const FString DataTypeName = Info.DataTypeName.ToString();
		return Algo::AnyOf(Terms, [&DataTypeName](const FString& Term) { return !DataTypeName.Contains(Term); });
	});
	return DataTypes;
}

FMetaSoundDataTypeInfo UMetaSoundDiscoveryToolset::GetDataTypeInfo(const FString& DataTypeName)
{
	return UMetaSoundEditorSubsystem::GetDataTypeInfo(FName(*DataTypeName));
}

TArray<FName> UMetaSoundDiscoveryToolset::FindRegisteredPages()
{
	return UE::MetaSoundToolset::Library::GetProjectPages();
}
