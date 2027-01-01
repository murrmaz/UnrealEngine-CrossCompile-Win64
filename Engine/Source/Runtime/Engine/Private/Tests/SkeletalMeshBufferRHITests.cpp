// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Rendering/MultiSizeIndexContainer.h"
#include "Rendering/SkeletalMeshAttributeVertexBuffer.h"
#include "Rendering/SkeletalMeshDuplicatedVerticesBuffer.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkinWeightProfile.h"
#include "RenderingThread.h"
#include "RHIResourceReplace.h"

// Both buffers are in RenderAssets, whose own tests run without an RHI and cover the bytes. This covers the RHI buffers.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBufferRHITest,
	"System.Engine.Rendering.SkeletalMeshBuffers.RHI",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter
	| EAutomationTestFlags::NonNullRHI)

bool FSkeletalMeshBufferRHITest::RunTest(const FString& Parameters)
{
	FDuplicatedVerticesBuffer Duplicates;
	Duplicates.Init(3, { { 0, { 2 } }, { 2, { 0 } } });

	FSkeletalMeshAttributeVertexBuffer Attributes;
	Attributes.Init(PF_R16F, 2, 1, { 1.0f, -2.0f });

	uint32 DuplicatesSize = 0;
	uint32 DuplicatesIndexSize = 0;
	bool bInitialized = false;
	bool bCopied = false;
	bool bMoved = false;
	bool bReleased = false;
	ENQUEUE_RENDER_COMMAND(SkeletalMeshBufferRHITest)([&](FRHICommandListImmediate& RHICmdList)
	{
		Duplicates.InitResource(RHICmdList);
		Attributes.InitResource(RHICmdList);
		bInitialized = IsValidRef(Duplicates.DuplicatedVerticesIndexBuffer)
			&& IsValidRef(Duplicates.LengthAndIndexDuplicatedVerticesIndexBuffer)
			&& Attributes.GetSRV() != nullptr;
		if (bInitialized)
		{
			DuplicatesSize = Duplicates.DuplicatedVerticesIndexBuffer.VertexBufferRHI->GetSize();
			DuplicatesIndexSize = Duplicates.LengthAndIndexDuplicatedVerticesIndexBuffer.VertexBufferRHI->GetSize();

			const FVertexBufferAndSRV& Source = Duplicates.DuplicatedVerticesIndexBuffer;
			FVertexBufferAndSRV Copy = Source;
			Copy.Size = 8;
			bCopied = Copy.VertexBufferRHI == Source.VertexBufferRHI && Copy.VertexBufferSRV == Source.VertexBufferSRV;

			const FVertexBufferAndSRV Moved = MoveTemp(Copy);
			bMoved = Moved.VertexBufferRHI == Source.VertexBufferRHI && Moved.VertexBufferSRV == Source.VertexBufferSRV
				&& Moved.Size == 8 && !Copy.VertexBufferRHI && !Copy.VertexBufferSRV;
		}

		Duplicates.ReleaseResource();
		Attributes.ReleaseResource();
		bReleased = !Duplicates.DuplicatedVerticesIndexBuffer.VertexBufferRHI
			&& !Duplicates.DuplicatedVerticesIndexBuffer.VertexBufferSRV
			&& !Duplicates.LengthAndIndexDuplicatedVerticesIndexBuffer.VertexBufferRHI
			&& !Duplicates.LengthAndIndexDuplicatedVerticesIndexBuffer.VertexBufferSRV
			&& Attributes.GetSRV() == nullptr;
	});
	FlushRenderingCommands();

	TestTrue(TEXT("Every buffer and its view are created"), bInitialized);
	TestEqual(TEXT("The duplicates buffer holds one index per duplicate"), DuplicatesSize, static_cast<uint32>(2 * sizeof(uint32)));
	TestEqual(TEXT("The length and index buffer holds one pair per vertex"), DuplicatesIndexSize, static_cast<uint32>(3 * sizeof(FIndexLengthPair)));
	TestTrue(TEXT("A copy refers to the same buffer and view"), bCopied);
	TestTrue(TEXT("A move takes the buffer, the view and the size"), bMoved);
	TestTrue(TEXT("Every buffer and its view are released"), bReleased);
	return true;
}

// The buffers of a LOD that streams keep their RHI reference, and get its contents replaced.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshStreamedBufferRHITest,
	"System.Engine.Rendering.SkeletalMeshBuffers.Streaming",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter
	| EAutomationTestFlags::NonNullRHI)

bool FSkeletalMeshStreamedBufferRHITest::RunTest(const FString& Parameters)
{
	FMultiSizeIndexContainer Indices;
	Indices.RebuildIndexBuffer(sizeof(uint16), { 0, 1, 2, 0 });
	Indices.SetOwnerName("SkeletalMeshStreamedBufferRHITest");
	Indices.InitResources();

#if WITH_EDITOR
	{
		FMultiSizeIndexContainer Copy(Indices);
		TestFalse(TEXT("A copied container has no index buffer"), Copy.IsIndexBufferValid());
		Copy.RebuildIndexBuffer(sizeof(uint16), { 0 });
		Copy = Indices;
		TestFalse(TEXT("Assigning a container removes the index buffer"), Copy.IsIndexBufferValid());
	}
#endif

	FSkinWeightInfo Weights;
	FMemory::Memzero(Weights);
	Weights.InfluenceWeights[0] = MAX_uint16;

	FSkinWeightVertexBuffer Base;
	Base.SetNeedsCPUAccess(true);
	Base.SetMaxBoneInfluences(4);
	Base = TArray<FSkinWeightInfo>{ Weights, Weights };

	const FSkinWeightProfileStack Stack(FName("Profile"));
	FSkinWeightProfilesData Profiles;
	Profiles.Init(&Base);
	Profiles.AddOverrideData("Profile").NumWeightsPerVertex = 4;
	Profiles.CreateDefaultOverrideBuffer("Profile", "SkeletalMeshStreamedBufferRHITest");
	const FSkinWeightVertexBuffer* ProfileBuffer = Profiles.GetDefaultOverrideBuffer();
	if (!TestNotNull(TEXT("The profile has a buffer"), ProfileBuffer))
	{
		Indices.ReleaseResources();
		FlushRenderingCommands();
		return false;
	}
	FlushRenderingCommands();

	FRHIBuffer* IndexRHI = Indices.GetIndexBuffer()->IndexBufferRHI;
	FRHIBuffer* ProfileRHI = ProfileBuffer->GetDataVertexBuffer()->VertexBufferRHI;
	if (TestNotNull(TEXT("The index buffer is created"), IndexRHI) && TestNotNull(TEXT("The profile buffer is created"), ProfileRHI))
	{
		const uint32 IndexSize = 4 * sizeof(uint16);
		const uint32 ProfileSize = Base.GetDataVertexBuffer()->GetVertexDataSize(); // the profile changes no vertex
		TestEqual(TEXT("Index buffer size"), IndexRHI->GetSize(), IndexSize);
		TestEqual(TEXT("Profile buffer size"), ProfileRHI->GetSize(), ProfileSize);

		ENQUEUE_RENDER_COMMAND(SkeletalMeshStreamOutTest)([&](FRHICommandListImmediate& RHICmdList)
		{
			FRHIResourceReplaceBatcher Batcher(RHICmdList);
			Indices.ReleaseRHIForStreaming(Batcher);
			Profiles.ReleaseRHIForStreaming(Batcher);
		});
		FlushRenderingCommands();
		TestEqual(TEXT("Index buffer size after streaming out"), IndexRHI->GetSize(), 0u);
		TestEqual(TEXT("Profile buffer size after streaming out"), ProfileRHI->GetSize(), 0u);

		ENQUEUE_RENDER_COMMAND(SkeletalMeshStreamInTest)([&](FRHICommandListImmediate& RHICmdList)
		{
			const FBufferRHIRef NewIndices = Indices.CreateRHIBuffer(RHICmdList);
			TArray<TPair<FSkinWeightProfileStack, FSkinWeightRHIInfo>> NewProfiles;
			Profiles.CreateRHIBuffers(RHICmdList, NewProfiles);

			FRHIResourceReplaceBatcher Batcher(RHICmdList);
			Indices.InitRHIForStreaming(NewIndices, Batcher);
			Profiles.InitRHIForStreaming(NewProfiles, Batcher);
			Profiles.MarkStreamedIn();
		});
		FlushRenderingCommands();
		TestEqual(TEXT("Index buffer size after streaming in"), IndexRHI->GetSize(), IndexSize);
		TestEqual(TEXT("Profile buffer size after streaming in"), ProfileRHI->GetSize(), ProfileSize);
		TestTrue(TEXT("The index buffer keeps its reference"), Indices.GetIndexBuffer()->IndexBufferRHI == IndexRHI);
		TestTrue(TEXT("The profile buffer keeps its reference"), ProfileBuffer->GetDataVertexBuffer()->VertexBufferRHI == ProfileRHI);
	}

	Indices.ReleaseResources();
	Profiles.ClearDefaultProfileStack();
	Profiles.ReleaseResources();
	FlushRenderingCommands();
	TestFalse(TEXT("The index buffer is released"), Indices.GetIndexBuffer()->IndexBufferRHI.IsValid());
	TestFalse(TEXT("The profile buffer is released"), Profiles.ContainsOverrideBuffer(Stack));
	return true;
}

// Without a CPU copy of the base weights, they are read back from the GPU to make the buffer of a profile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkinWeightProfileReadbackRHITest,
	"System.Engine.Rendering.SkeletalMeshBuffers.ProfileReadback",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter
	| EAutomationTestFlags::NonNullRHI)

bool FSkinWeightProfileReadbackRHITest::RunTest(const FString& Parameters)
{
	IConsoleVariable* AllowCPU = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SkinWeightProfile.AllowCPU"));
	IConsoleVariable* HandleDelayedLoads = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SkinWeightProfile.HandleDelayedLoads"));
	if (!TestNotNull(TEXT("The variable that allows the CPU copy exists"), AllowCPU)
		|| !TestNotNull(TEXT("The variable that handles delayed loads exists"), HandleDelayedLoads))
	{
		return false;
	}
	// The CPU copy of the base weights is only ignored if both have these values
	const FName TestTag("SkinWeightProfileReadbackTest");
	AllowCPU->Set(0, ECVF_SetByTemp, TestTag);
	HandleDelayedLoads->Set(1, ECVF_SetByTemp, TestTag);
	ON_SCOPE_EXIT
	{
		AllowCPU->Unset(ECVF_SetByTemp, TestTag);
		HandleDelayedLoads->Unset(ECVF_SetByTemp, TestTag);
	};
	// A value that was typed in the console wins over these
	if (!TestEqual(TEXT("The CPU copy is turned off"), AllowCPU->GetInt(), 0)
		|| !TestEqual(TEXT("Delayed loads are handled"), HandleDelayedLoads->GetInt(), 1))
	{
		return false;
	}

	FSkinWeightInfo BaseWeights;
	FMemory::Memzero(BaseWeights);
	BaseWeights.InfluenceBones[0] = 1;
	BaseWeights.InfluenceWeights[0] = MAX_uint16;
	FSkinWeightInfo ProfileWeights = BaseWeights;
	ProfileWeights.InfluenceBones[0] = 2;

	TRefCountPtr<FSkeletalMeshLODRenderData> LOD = MakeRefCount<FSkeletalMeshLODRenderData>();
	FSkinWeightVertexBuffer& Base = LOD->SkinWeightVertexBuffer;
	Base.SetNeedsCPUAccess(true);
	Base.SetMaxBoneInfluences(4);
	Base = TArray<FSkinWeightInfo>{ BaseWeights, BaseWeights };
	Base.BeginInitResources();

	auto FinishGPUWork = []
	{
		ENQUEUE_RENDER_COMMAND(SkinWeightProfileReadbackTest)([](FRHICommandListImmediate& RHICmdList)
		{
			RHICmdList.SubmitAndBlockUntilGPUIdle();
		});
		FlushRenderingCommands();
	};
	FinishGPUWork(); // the weights have to be on the GPU before they can be read back

	FSkinWeightProfilesData& Profiles = LOD->SkinWeightProfilesData;
	Profiles.Init(&Base);
	FRuntimeSkinWeightProfileData& Profile = Profiles.AddOverrideData("Profile");
	Profile.NumWeightsPerVertex = 4;
	Profile.BoneIDs = { 2, 0, 0, 0 };
	Profile.BoneWeights = { 255, 0, 0, 0 };
	Profile.VertexIndexToInfluenceOffset.Add(1, 0);

	const FSkinWeightProfileStack Stack(FName("Profile"));
	const FSkinWeightVertexBuffer* Buffer = LOD->GetSkinWeightProfileVertexBuffer(Stack);
	TestNull(TEXT("The buffer is not ready before the readback"), Buffer);
	TestTrue(TEXT("The stack waits for the readback"), Profiles.GetPendingProfileStack() == Stack);

	// Every call runs the next step of the readback
	for (int32 Step = 0; Step < 20 && !Buffer; ++Step)
	{
		FinishGPUWork();
		Buffer = LOD->GetSkinWeightProfileVertexBuffer(Stack);
	}

	if (TestNotNull(TEXT("The readback makes the buffer"), Buffer))
	{
		const FSkinWeightInfo ReadBack = Buffer->GetVertexSkinWeights(0);
		const FSkinWeightInfo Overridden = Buffer->GetVertexSkinWeights(1);
		TestEqual(TEXT("Bone of the vertex that is not in the profile"), static_cast<int32>(ReadBack.InfluenceBones[0]), static_cast<int32>(BaseWeights.InfluenceBones[0]));
		TestEqual(TEXT("Weight of the vertex that is not in the profile"), static_cast<int32>(ReadBack.InfluenceWeights[0]), static_cast<int32>(BaseWeights.InfluenceWeights[0]));
		TestEqual(TEXT("Bone of the vertex in the profile"), static_cast<int32>(Overridden.InfluenceBones[0]), static_cast<int32>(ProfileWeights.InfluenceBones[0]));
		TestEqual(TEXT("Weight of the vertex in the profile"), static_cast<int32>(Overridden.InfluenceWeights[0]), static_cast<int32>(ProfileWeights.InfluenceWeights[0]));
		TestTrue(TEXT("No stack waits any more"), Profiles.GetPendingProfileStack().IsEmpty());
	}

	Profiles.ReleaseResources();
	Base.BeginReleaseResources();
	FlushRenderingCommands();
	return true;
}

#endif
