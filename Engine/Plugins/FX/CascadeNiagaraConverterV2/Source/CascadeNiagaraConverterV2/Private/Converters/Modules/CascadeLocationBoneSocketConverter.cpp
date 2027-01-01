// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Converters/IFXConverters.h"
#include "Converters/FXConverterFactories.h"
#include "Conversion/CascadeNiagaraConverterPaths.h"
#include "Conversion/CascadeNiagaraScriptInputs.h"
#include "Core/CascadeNiagaraConversionContexts.h"

#include "NiagaraDataInterfaceArrayFloat.h"
#include "NiagaraDataInterfaceSkeletalMesh.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Particles/Location/ParticleModuleLocationBoneSocket.h"
#include "SkeletalMeshEngineData.h"

namespace CascadeLocationBoneSocketConverterPrivate
{
	// Matches the Mode input of the CascadeBoneSocketLocation code modules.
	enum class EBoneSocketMode : int32
	{
		FilteredBones = 0,
		FilteredSockets = 1,
		AllBones = 2,
	};

	// The module inputs both code modules share; each module gets its own copies of the data interfaces.
	void SetSharedInputs(UCascadeConvScriptContext* Script, const UNiagaraDataInterfaceSkeletalMesh* SkelDI, const TArray<FVector>& EntryOffsets, bool bUseEntryOffsets, const FVector& UniversalOffset, EBoneSocketMode Mode)
	{
		using namespace CascadeConv;

		UNiagaraDataInterfaceArrayFloat3* OffsetArrayDI = NewObject<UNiagaraDataInterfaceArrayFloat3>();
		OffsetArrayDI->FloatData = EntryOffsets;

		Script->SetParameter(TEXT("SkeletalMesh"), CreateScriptInputDI(DuplicateObject<UNiagaraDataInterfaceSkeletalMesh>(SkelDI, GetTransientPackage())));
		Script->SetParameter(TEXT("EntryOffsets"), CreateScriptInputDI(OffsetArrayDI));
		Script->SetParameter(TEXT("UseEntryOffsets"), CreateScriptInputBool(bUseEntryOffsets));
		Script->SetParameter(TEXT("UniversalOffset"), CreateScriptInputVector(UniversalOffset));
		Script->SetParameter(TEXT("Mode"), CreateScriptInputInt(static_cast<int32>(Mode)));
	}
}

// Converts to the CascadeBoneSocketLocation code modules, which reproduce Cascade's placement: the chosen bone or socket
// overwrites the position as BonePosition + BoneRotation * (BoneScale * (UniversalOffset + entry offset)), and a particle
// keeps its position when there is no mesh or the entry does not resolve.
class FCascadeLocationBoneSocketConverter : public IFXModuleConverter
{
public:
	virtual UClass* GetInputCascadeModuleClass() const override { return UParticleModuleLocationBoneSocket::StaticClass(); }
	virtual const TCHAR* GetConverterName() const override { return TEXT("CascadeLocationBoneSocketConverter"); }

	virtual void Convert(const FFXModuleConverterArgs& Args) override
	{
		using namespace CascadeConv;
		using namespace CascadeLocationBoneSocketConverterPrivate;

		UParticleModuleLocationBoneSocket* Module = CastChecked<UParticleModuleLocationBoneSocket>(Args.CascadeModule);
		UCascadeConvEmitterContext* Emitter = Args.EmitterContext;

		const bool bSampleBones = Module->SourceType == BONESOCKETSOURCE_Bones;
		const bool bHasSourceLocations = Module->SourceLocations.Num() > 0;

		UNiagaraDataInterfaceSkeletalMesh* SkelDI = NewObject<UNiagaraDataInterfaceSkeletalMesh>();
#if WITH_EDITORONLY_DATA
		SkelDI->PreviewMesh = Module->EditorSkelMesh;
#endif

		TArray<FName> LocationNames;
		TArray<FVector> EntryOffsets;
		bool bUseEntryOffsets = false;
		for (const FLocationBoneSocketInfo& SourceLocation : Module->SourceLocations)
		{
			LocationNames.Add(SourceLocation.BoneSocketName);
			EntryOffsets.Add(SourceLocation.Offset);
			bUseEntryOffsets |= !SourceLocation.Offset.IsNearlyZero();
		}

		// Cascade's SetSourceIndexMode: a listed set of entries, otherwise every bone or socket on the mesh.
		EBoneSocketMode Mode = bSampleBones ? EBoneSocketMode::FilteredBones : EBoneSocketMode::FilteredSockets;
		if (bHasSourceLocations)
		{
			if (bSampleBones) { SkelDI->FilteredBones = LocationNames; }
			else { SkelDI->FilteredSockets = LocationNames; }
		}
		else if (bSampleBones)
		{
			Mode = EBoneSocketMode::AllBones;
			if (Module->bInheritBoneVelocity)
			{
				Emitter->Log(TEXT("Cascade Bone/Socket Location samples a pre-selected random set of bones when inheriting bone velocity; converted as random selection over every bone."), ENiagaraMessageSeverity::Info);
			}
		}
		else
		{
			// The data interface has no "every socket" query, so filter on every socket the preview mesh defines.
#if WITH_EDITORONLY_DATA
			if (Module->EditorSkelMesh != nullptr)
			{
				for (const USkeletalMeshSocket* Socket : Module->EditorSkelMesh->GetPartial<FSkeletalMeshEngineData>().GetActiveSocketList())
				{
					if (Socket != nullptr) { SkelDI->FilteredSockets.Add(Socket->SocketName); }
				}
			}
#endif
			if (SkelDI->FilteredSockets.Num() == 0)
			{
				Emitter->Log(TEXT("Bone/Socket Location samples all sockets, but none could be enumerated from the mesh; the converted emitter samples no sockets. Specify sockets explicitly."), ENiagaraMessageSeverity::Warning);
			}
		}

		// Cascade takes the direct attach parent's skeletal mesh, else the mesh actor named by the actor parameter.
		SkelDI->SourceMode = ENDISkeletalMesh_SourceMode::AttachParentOrUserParameter;
		if (!Module->SkelMeshActorParamName.IsNone())
		{
			UCascadeConvSystemContext* Ctx = GetActiveConversion();
			const FString UserName = TEXT("User.") + Module->SkelMeshActorParamName.ToString();
			const FNiagaraTypeDefinition ObjectType(UObject::StaticClass());
			if (Ctx != nullptr && Ctx->RegisterUserParameter(UserName, ObjectType, TConstArrayView<uint8>()))
			{
				SkelDI->MeshUserParameter.Parameter = FNiagaraVariable(ObjectType, FName(*UserName));
			}
			else
			{
				Emitter->Log(FString::Printf(TEXT("Bone/Socket Location: user parameter \"%ls\" already exists with another type, so only the attach parent can supply the source mesh."), *UserName), ENiagaraMessageSeverity::Warning);
			}
		}

		UCascadeConvScriptContext* SpawnScript = Emitter->FindOrAddModuleScript(
			TEXT("CascadeBoneSocketLocation"),
			FCascadeConvCreateScriptContextArgs(CreateAssetData(CascadeConvPaths::Script_CascadeBoneSocketLocation)),
			ECascadeConvScriptExecutionCategory::ParticleSpawn);
		SetSharedInputs(SpawnScript, SkelDI, EntryOffsets, bUseEntryOffsets, Module->UniversalOffset, Mode);

		const bool bRandom = Module->SelectionMethod == BONESOCKETSEL_Random || (!bHasSourceLocations && bSampleBones && Module->bInheritBoneVelocity);
		SpawnScript->SetParameter(TEXT("Sequential"), CreateScriptInputBool(!bRandom));
		if (bRandom)
		{
			UCascadeConvScriptContext* RandScript = CreateScriptContext(FCascadeConvCreateScriptContextArgs(CreateAssetData(CascadeConvPaths::DI_RandomRangeFloat)));
			RandScript->SetParameter(TEXT("Minimum"), CreateScriptInputFloat(0.0f));
			RandScript->SetParameter(TEXT("Maximum"), CreateScriptInputFloat(1.0f));
			SpawnScript->SetParameter(TEXT("RandomValue"), CreateScriptInputDynamic(RandScript, ECascadeConvScriptInputType::Float));
		}
		SpawnScript->SetParameter(TEXT("InheritVelocity"), CreateScriptInputBool(Module->bInheritBoneVelocity != 0));
		SpawnScript->SetParameter(TEXT("InheritVelocityScale"), CreateScriptInputFloat(Module->InheritVelocityScale));

		if (Module->bUpdatePositionEachFrame)
		{
			UCascadeConvScriptContext* UpdateScript = Emitter->FindOrAddModuleScript(
				TEXT("CascadeBoneSocketLocationUpdate"),
				FCascadeConvCreateScriptContextArgs(CreateAssetData(CascadeConvPaths::Script_CascadeBoneSocketLocationUpdate)),
				ECascadeConvScriptExecutionCategory::ParticleUpdate);
			SetSharedInputs(UpdateScript, SkelDI, EntryOffsets, bUseEntryOffsets, Module->UniversalOffset, Mode);
		}
	}
};

TUniquePtr<IFXModuleConverter> CascadeConvFactories::MakeLocationBoneSocketConverter()
{
	return MakeUnique<FCascadeLocationBoneSocketConverter>();
}
