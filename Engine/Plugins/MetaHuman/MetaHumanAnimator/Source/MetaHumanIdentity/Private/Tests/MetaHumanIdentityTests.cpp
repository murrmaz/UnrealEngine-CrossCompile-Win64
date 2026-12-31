// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HAL/FileManager.h"
#include "Internationalization/Internationalization.h"
#include "Internationalization/Text.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"

#include "Animation/AnimBlueprintGeneratedClass.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/AnimInstance.h"
#include "Rendering/SkeletalMeshModel.h"

#include "MetaHumanIdentity.h"
#include "MetaHumanIdentityParts.h"
#include "MetaHumanIdentityPose.h"
#include "MetaHumanIdentityPromotedFrames.h"
#include "MetaHumanFaceContourTrackerAsset.h"

#include "CaptureData.h"

#include "Engine/SkeletalMesh.h"

#include "SkeletalMeshAttributes.h"
#include "DNAUtils.h"
#include "MetaHumanCommonDataUtils.h"
#include "InterchangeDnaModule.h"


#if WITH_AUTOMATION_TESTS

namespace UE::MetaHuman::Private
{

/** Saves a face with one pose to a temporary package and loads it again. Returns nullptr if the save or the load fails */
static UMetaHumanIdentityPose* SaveAndReloadPose(EIdentityPoseType InPoseType, const FText& InPoseName)
{
	const FString PackageName = FString::Printf(TEXT("/Temp/MetaHumanIdentityPoseTest_%s"), *FGuid::NewGuid().ToString());
	const FString PackageFilename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());

	UPackage* Package = CreatePackage(*PackageName);
	UMetaHumanIdentityFace* Face = NewObject<UMetaHumanIdentityFace>(Package, TEXT("Face"), RF_Public | RF_Standalone);
	UMetaHumanIdentityPose* Pose = NewObject<UMetaHumanIdentityPose>(Face);
	Face->AddPoseOfType(InPoseType, Pose);
	Pose->PoseName = InPoseName;

	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*PackageFilename, /*RequireExists*/ false, /*EvenReadOnly*/ true, /*Quiet*/ true);
	};

	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
	const bool bSaved = UPackage::SavePackage(Package, Face, *PackageFilename, SaveArgs);

	// Release the name so that the load reads the file and does not return the package in memory
	ResetLoaders(Package);
	Face->ClearFlags(RF_Public | RF_Standalone);
	Package->Rename(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/MetaHumanIdentityPoseTest_Old")).ToString(), nullptr, REN_DontCreateRedirectors | REN_NonTransactional | REN_DoNotDirty);

	if (!bSaved)
	{
		return nullptr;
	}

	UPackage* LoadedPackage = LoadPackage(nullptr, *PackageName, LOAD_None);
	UMetaHumanIdentityFace* LoadedFace = LoadedPackage ? FindObject<UMetaHumanIdentityFace>(LoadedPackage, TEXT("Face")) : nullptr;
	if (LoadedPackage)
	{
		// Close the file so that it can be deleted, and let garbage collection remove the face after the test
		ResetLoaders(LoadedPackage);
	}
	if (!LoadedFace || LoadedFace == Face)
	{
		return nullptr;
	}
	LoadedFace->ClearFlags(RF_Public | RF_Standalone);
	return LoadedFace->FindPoseByType(InPoseType);
}

}

IMPLEMENT_COMPLEX_AUTOMATION_TEST(FMetaHumanIdentityTest, "MetaHuman.Identity", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanIdentityTemplate2MHTest, "MetaHuman.Identity.Template to MH", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

void FMetaHumanIdentityTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	TArray<FString> Tests;

	Tests.Add("Pose");
	Tests.Add("Face");
	Tests.Add("PoseName");
	Tests.Add("PoseIcon");

	for (const FString& Test : Tests)
	{
		OutBeautifiedNames.Add(Test);
		OutTestCommands.Add(Test);
	}
}

bool FMetaHumanIdentityTest::RunTest(const FString& InTestCommand)
{
	bool bIsOK = true;
	if (InTestCommand == "Pose")
	{
		TStrongObjectPtr<UMetaHumanIdentityPose> Pose(NewObject<UMetaHumanIdentityPose>());
		UTEST_NULL("Newly created pose doesn't have capture data set", Pose->GetCaptureData());
		UTEST_FALSE("Newly created pose doesn't have capture data set", Pose->IsCaptureDataValid());
		UTEST_TRUE("Newly created pose doesn't have valid frames", Pose->PromotedFrames.IsEmpty());
		UTEST_NULL("Newly created pose doesn't have valid promoted frame class", Pose->PromotedFrameClass);
		UTEST_TRUE("Newly created pose doesn't have valid frames", Pose->GetAllPromotedFramesWithValidContourData().IsEmpty());
		UTEST_TRUE("Newly created pose doesn't have valid frames", Pose->GetValidContourDataFramesFrontFirst().IsEmpty());
		UTEST_NULL("Newly created pose doesn't have frontal view frame", Pose->GetFrontalViewPromotedFrame());
		UTEST_EQUAL("Newly created pose doesn't have its type set", Pose->PoseType, EIdentityPoseType::Invalid);
		UTEST_TRUE("Newly created pose doesn't have name set", Pose->PoseName.IsEmptyOrWhitespace());
		UTEST_NULL("Newly created pose doesn't have a capture data scene component", Pose->CaptureDataSceneComponent);
		UTEST_FALSE("Newly created pose has eye fitting disabled", Pose->bFitEyes);
		UTEST_EQUAL("Newly create pose has identity pose transform", Pose->PoseTransform, FTransform::Identity);
		
		UMetaHumanFaceContourTrackerAsset* DefaultTracker = UMetaHumanFaceContourTrackerAsset::LoadDefaultTracker();
		UTEST_NOT_NULL("Default tracker is valid", DefaultTracker);

		UTEST_TRUE("Newly created pose should load the default tracker", Pose->DefaultTracker == DefaultTracker);
	}
	else if (InTestCommand == "Face")
	{
		TStrongObjectPtr<UMetaHumanIdentityFace> Face(NewObject<UMetaHumanIdentityFace>());
		UTEST_FALSE("Cannot conform newly created faces", Face->CanConform());
		UTEST_TRUE("Face should not have poses when newly created", Face->GetPoses().IsEmpty());
		UTEST_EQUAL("Face should be named 'Face'", Face->GetPartName().ToString(), NSLOCTEXT("FaceTest", "FacePartName", "Face").ToString());
		UTEST_FALSE("Newly created face can't conform", Face->CanConform());

		TStrongObjectPtr<UMetaHumanIdentityPose> NeutralPose(NewObject<UMetaHumanIdentityPose>(Face.Get()));
		UTEST_NOT_NULL("Neutral pose should be valid", NeutralPose.Get());

		Face->AddPoseOfType(EIdentityPoseType::Neutral, NeutralPose.Get());
		UTEST_TRUE("Face has neutral pose", Face->FindPoseByType(EIdentityPoseType::Neutral) == NeutralPose.Get());

		UTEST_FALSE("Face cannot conform without an initialized captured data", Face->CanConform());

		// Keep the capture data alive until we can add a GC visible reference to the neutral pose
		TStrongObjectPtr<UMeshCaptureData> CaptureData(NewObject<UMeshCaptureData>());
		UTEST_NOT_NULL("CaptureData should be valid", CaptureData.Get());
		UTEST_FALSE("CaptureData is not initialized by default", CaptureData->IsInitialized(ECaptureDataInitializedCheck::Full));

		// Load some static mesh to validate the capture data
		CaptureData->TargetMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Script/Engine.StaticMesh'/Engine/BasicShapes/Cube.Cube'"));

		UTEST_TRUE("CaptureData should be valid with a TargetMesh set", CaptureData->IsInitialized(ECaptureDataInitializedCheck::Full));

		NeutralPose->SetCaptureData(CaptureData.Get());

		int32 FrameIndex = 0;
		UMetaHumanIdentityPromotedFrame* PromotedFrame = NeutralPose->AddNewPromotedFrame(FrameIndex);
		UTEST_NOT_NULL("PromotedFrame should be valid", PromotedFrame);
		UTEST_TRUE("PromotedFrame should be a camera frame", PromotedFrame->IsA<UMetaHumanIdentityCameraFrame>());
		UTEST_FALSE("Frame shouldn't be set a front frame", PromotedFrame->bIsFrontView);
		UTEST_TRUE("Frame should be created as used to solve", PromotedFrame->bUseToSolve);

		UTEST_FALSE("Cannot conform without valid promoted frames", Face->CanConform());

		// Create some dummy tracking contour data
		FTrackingContour TrackingContour;
		TrackingContour.DensePoints.Add(FVector2D::ZeroVector);
		TrackingContour.State.bActive = true;
		PromotedFrame->ContourData->FrameTrackingContourData.TrackingContours.Add(TEXT("Some Curve"), TrackingContour);

		UTEST_FALSE("Cannot conform without the front frame set", Face->CanConform());

		PromotedFrame->bIsFrontView = true;

		UTEST_TRUE("Should be able to conform with a frame set as the front view", Face->CanConform());
	}
	else if (InTestCommand == "PoseName")
	{
		const TPair<EIdentityPoseType, FString> ExpectedKeys[] =
		{
			{ EIdentityPoseType::Neutral, TEXT("NeutralPoseName") },
			{ EIdentityPoseType::Teeth, TEXT("TeethPoseName") },
			{ EIdentityPoseType::Custom, TEXT("CustomPoseName") },
		};
		const FTextKey ExpectedNamespace = TEXT("MetaHumanIdentityPose");

		for (const TPair<EIdentityPoseType, FString>& Expected : ExpectedKeys)
		{
			const FString TypeName = UMetaHumanIdentityPose::PoseTypeAsString(Expected.Key);
			const FTextId ExpectedId(ExpectedNamespace, Expected.Value);

			TStrongObjectPtr<UMetaHumanIdentityFace> Face(NewObject<UMetaHumanIdentityFace>());
			UMetaHumanIdentityPose* NewPose = NewObject<UMetaHumanIdentityPose>(Face.Get());
			Face->AddPoseOfType(Expected.Key, NewPose);
			TestTrue(FString::Printf(TEXT("New %s pose has a localizable name"), *TypeName), FTextInspector::GetTextId(NewPose->PoseName) == ExpectedId);

			TStrongObjectPtr<UMetaHumanIdentityPose> LoadedPose(UE::MetaHuman::Private::SaveAndReloadPose(Expected.Key, NewPose->PoseName));
			if (TestNotNull(FString::Printf(TEXT("%s pose loads"), *TypeName), LoadedPose.Get()))
			{
				TestTrue(FString::Printf(TEXT("Loaded %s pose keeps its localization key"), *TypeName), FTextInspector::GetTextId(LoadedPose->PoseName) == ExpectedId);
			}
		}

		TStrongObjectPtr<UMetaHumanIdentityPose> OldPose(UE::MetaHuman::Private::SaveAndReloadPose(EIdentityPoseType::Neutral, FText::FromString(TEXT("Neutral Pose"))));
		if (TestNotNull(TEXT("Pose with a name that has no key loads"), OldPose.Get()))
		{
			TestTrue(TEXT("Load gives a localizable name to an old Neutral pose"), FTextInspector::GetTextId(OldPose->PoseName) == FTextId(ExpectedNamespace, TEXT("NeutralPoseName")));
		}

		TestEqual(TEXT("A type without a default name gets an untranslated name"), UMetaHumanIdentityPose::GetDefaultPoseName(EIdentityPoseType::Invalid).ToString(), FString(TEXT("Invalid Pose")));

		const FString UserName = TEXT("My Pose");
		TStrongObjectPtr<UMetaHumanIdentityPose> UserPose(UE::MetaHuman::Private::SaveAndReloadPose(EIdentityPoseType::Custom, FText::FromString(UserName)));
		if (TestNotNull(TEXT("Custom pose with a user name loads"), UserPose.Get()))
		{
			TestEqual(TEXT("Load does not change the name of a custom pose"), FTextInspector::GetSourceStringRef(UserPose->PoseName), UserName);
		}
	}
	else if (InTestCommand == "PoseIcon")
	{
#if ENABLE_LOC_TESTING
		FInternationalization::FCultureStateSnapshot CultureState;
		FInternationalization::Get().BackupCultureState(CultureState);
		ON_SCOPE_EXIT
		{
			FInternationalization::Get().RestoreCultureState(CultureState);
		};

		// This culture changes all localizable text, which includes enum display names that have no translation
		UTEST_TRUE("Test culture is set", FInternationalization::Get().SetCurrentLanguageAndLocale(TEXT("LEET")));
		UTEST_NOT_EQUAL("Enum display names are different in the test culture", StaticEnum<EIdentityPoseType>()->GetDisplayNameTextByValue(static_cast<int64>(EIdentityPoseType::Neutral)).ToString(), FString(TEXT("Neutral")));

		for (const EIdentityPoseType PoseType : { EIdentityPoseType::Neutral, EIdentityPoseType::Teeth, EIdentityPoseType::Custom })
		{
			TStrongObjectPtr<UMetaHumanIdentityPose> Pose(NewObject<UMetaHumanIdentityPose>());
			Pose->PoseType = PoseType;
			TestNotNull(FString::Printf(TEXT("%s pose has an icon"), *UMetaHumanIdentityPose::PoseTypeAsString(PoseType)), Pose->GetPoseIcon().GetOptionalIcon());
		}
#endif
	}
	else
	{
		bIsOK &= TestTrue(TEXT("Known test"), false);
	}

	return bIsOK;
}

/**
 *  Template to MetaHuman related test
 */

bool FMetaHumanIdentityTemplate2MHTest::RunTest(const FString& Parameters)
{
#if WITH_EDITOR
	FInterchangeDnaModule& DNAImportModule = FInterchangeDnaModule::GetModule();
	const FString OutputDir = FPaths::ProjectIntermediateDir() / "IdentityTest";

	FString FaceDNAPath = FMetaHumanCommonDataUtils::GetArchetypeDNAPath(EMetaHumanImportDNAType::Face);
	TSharedPtr<IDNAReader> FaceDnaReader = ReadDNAFromFile(FaceDNAPath);

	USkeleton* FaceSkel = LoadObject<USkeleton>(nullptr, FMetaHumanCommonDataUtils::GetAnimatorPluginFaceSkeletonPath());
	
	USkeletalMesh* PluginSkelMesh = DNAImportModule.ImportSync("Template_2MHMesh", "/Game/TestData/", FaceDnaReader, FaceSkel);
	bool bIsOK = TestNotNull(TEXT("Valid Archetype"), PluginSkelMesh);

	// Create a incompatible static mesh using a default editor object
	FString LoadedObjectType = TEXT("EditorCylinder");
	UObject* EditorCylinder = (UStaticMesh*)StaticLoadObject(UStaticMesh::StaticClass(),
		NULL,
		*FString::Printf(TEXT("/Engine/EditorMeshes/%s.%s"), *LoadedObjectType, *LoadedObjectType),
		NULL,
		LOAD_None,
		NULL);


	// Test an incompatible static mesh fails
	bIsOK = TestEqual(TEXT("Incompatible Static Mesh"), UMetaHumanIdentityFace::CheckTargetTemplateMesh(EditorCylinder), ETargetTemplateCompatibility::MismatchNumVertices);
	// Test a compatible skeletal mesh succeeds
	bIsOK = TestEqual(TEXT("Compatible Skeletal Mesh"), UMetaHumanIdentityFace::CheckTargetTemplateMesh(PluginSkelMesh), ETargetTemplateCompatibility::Valid);
#endif

	return bIsOK;
}

#endif
