// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Materials/Translation/MaterialTranslationQueries.h"

#include "Algo/Find.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Engine/Font.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCollection.h"
#include "MaterialShared.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/MaterialInterface.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExterns.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "String/Find.h"

namespace MaterialTranslation
{

void WalkValueSubgraph(const MIR::FModule& Module, const MIR::FValue* RootValue, MIR::EStage RootStage, FValueVisitorFn Visitor, TOptional<FSelectBranchArmFn> SelectBranchArm)
{
	if (!RootValue)
	{
		return;
	}

	struct FStackItem
	{
		const MIR::FValue* Value;
		MIR::EStage Stage;
		MIR::FComponentMask Mask;
	};

	using FVisitKey = TPair<const MIR::FValue*, MIR::EStage>;
	TMap<FVisitKey, MIR::FComponentMask> VisitedMasks;
	const FMaterialModuleData* ModuleData = Module.UserData().Get<FMaterialModuleData>();
	TMap<const MIR::FValue*, const MIR::FLoop*> IterationValueToLoop;
	TArray<FStackItem, TInlineAllocator<64>> Stack;

	auto Push = [&Stack, &VisitedMasks](const MIR::FValue* Value, MIR::EStage Stage, MIR::FComponentMask Mask)
	{
		if (!Value || Mask == 0 || Value->Type.IsString())
		{
			return;
		}

		const MIR::FComponentMask AlreadyVisited = VisitedMasks.FindRef({ Value, Stage });
		const MIR::FComponentMask Missing = Mask & ~AlreadyVisited;
		if (Missing != 0)
		{
			Stack.Push({ Value, Stage, Missing });
		}
	};

	Push(RootValue, RootStage, MIR::AllComponentsMask);

	while (!Stack.IsEmpty())
	{
		const FStackItem Item = Stack.Pop(EAllowShrinking::No);
		MIR::FComponentMask& VisitedMask = VisitedMasks.FindOrAdd({ Item.Value, Item.Stage }, 0);
		const MIR::FComponentMask NewMask = Item.Mask & ~VisitedMask;
		if (NewMask == 0)
		{
			continue;
		}

		const bool bFirstVisit = (VisitedMask == 0);
		VisitedMask |= NewMask;

		if (bFirstVisit && !Visitor(Item.Value, Item.Stage))
		{
			return;
		}

		switch (Item.Value->Kind)
		{
			case MIR::VK_Branch:
			{
				if (SelectBranchArm.IsSet())
				{
					const MIR::FBranch* Branch = static_cast<const MIR::FBranch*>(Item.Value);
					if (const MIR::FValue* SelectedArm = (*SelectBranchArm)(Branch))
					{
						Push(SelectedArm, Item.Stage, NewMask);
						continue;
					}
				}
				break;
			}
			case MIR::VK_GetVertexInterpolator:
			{
				const MIR::FGetVertexInterpolator* GetVI = static_cast<const MIR::FGetVertexInterpolator*>(Item.Value);
				if (GetVI->SetInstr)
				{
					Push(GetVI->SetInstr, MIR::Stage_Vertex, MIR::AllComponentsMask);
				}
				break;
			}
			case MIR::VK_Call:
			{
				const MIR::FCall* Call = static_cast<const MIR::FCall*>(Item.Value);
				if (Call->Function && Call->Function->Kind == MIR::FFunctionKind::Graph)
				{
					const MIR::FFunctionGraph* GraphFunc = static_cast<const MIR::FFunctionGraph*>(Call->Function);
					if (GraphFunc->EntryPointIndex >= 0 && GraphFunc->EntryPointIndex < Module.GetNumEntryPoints())
					{
						const MIR::FModule::FEntryPoint& Body = Module.GetEntryPoint(GraphFunc->EntryPointIndex);
						for (const MIR::FInstruction* Output : Body.Outputs)
						{
							Push(Output, Body.Stage, MIR::AllComponentsMask);
						}
					}
				}
				break;
			}
			case MIR::VK_Loop:
			{
				const MIR::FLoop* Loop = static_cast<const MIR::FLoop*>(Item.Value);
				if (Loop->IterationValueArg)
				{
					IterationValueToLoop.Add(Loop->IterationValueArg, Loop);
					const MIR::FComponentMask IterVisited = VisitedMasks.FindRef({ Loop->IterationValueArg, Item.Stage });
					if ((IterVisited & ~VisitedMask) != 0)
					{
						Push(Loop, Item.Stage, IterVisited & ~VisitedMask);
					}
				}
				break;
			}
			case MIR::VK_LoopIterationValue:
			{
				if (const MIR::FLoop* const* LoopPtr = IterationValueToLoop.Find(Item.Value))
				{
					Push(*LoopPtr, Item.Stage, NewMask);
				}
				break;
			}
			case MIR::VK_Extern:
			{
				// In non-compatibility mode, pixel/compute reads of a customized UV depend on that UV's vertex-stage output graph.
				// Legacy FHLSLMaterialTranslator::TextureCoordinate only marked the UV slot without traversing CustomizedUVs.
				if (Item.Stage != MIR::Stage_Vertex && ModuleData && !ModuleData->bCompatibilityMode)
				{
					if (const Private::FTexCoord* TexCoord = Item.Value->AsExternDefinition<Private::FTexCoord>())
					{
						if (TexCoord->Index >= 0 && TexCoord->Index < MP_NumCustomizedUVs)
						{
							if (const MIR::FRootOutput* CustomizedUVOutput = ModuleData->CustomizedUVOutputs[TexCoord->Index])
							{
								Push(CustomizedUVOutput->Arg, MIR::Stage_Vertex, MIR::AllComponentsMask);
							}
						}
					}
				}
				break;
			}
			default:
				break;
		}

		TConstArrayView<MIR::FValue*> Uses = Item.Value->GetUsesInStage(Item.Stage);
		for (int32 UseIndex = 0; UseIndex < Uses.Num(); ++UseIndex)
		{
			const MIR::FValue* UseValue = Uses[UseIndex];
			if (!UseValue)
			{
				continue;
			}

			const MIR::FComponentMask UseMask = Item.Value->MapComponentsToUse(UseIndex, NewMask);
			if (UseMask != 0)
			{
				Push(UseValue, Item.Stage, UseMask);
			}
		}
	}
}

void WalkMaterialProperty(const MIR::FModule& Module, EMaterialProperty Property, FValueVisitorFn Visitor, TOptional<FSelectBranchArmFn> SelectBranchArm)
{
	MIR::EStage Stage = MIR::Stage_Pixel;
	if (const MIR::FRootOutput* Output = FindPropertyOutput(Module, Property, &Stage))
	{
		WalkValueSubgraph(Module, Output->Arg, Stage, Visitor, SelectBranchArm);
	}
}

const MIR::FRootOutput* FindPropertyOutput(const MIR::FModule& Module, EMaterialProperty Property, MIR::EStage* OutStage)
{
	const FMaterialModuleData* ModuleData = Module.UserData().Get<FMaterialModuleData>();
	if (!ModuleData || Property >= MP_MAX || Property == MP_CustomOutput || Property == MP_MaterialAttributes)
	{
		return nullptr;
	}

	if (Property >= MP_CustomizedUVs0 && Property <= MP_LastCustomizedUVs)
	{
		const MIR::FRootOutput* Output = ModuleData->CustomizedUVOutputs[Property - MP_CustomizedUVs0];
		if (Output && OutStage)
		{
			*OutStage = MIR::Stage_Vertex;
		}
		return Output;
	}

	int32 EntryPointIndex = ModuleData->EntryPoints.PixelStage;
	MIR::EStage Stage = MIR::Stage_Pixel;
	if (Property == MP_WorldPositionOffset)
	{
		EntryPointIndex = ModuleData->EntryPoints.WorldPositionOffset;
		Stage = MIR::Stage_Vertex;
	}

	if (EntryPointIndex < 0 || EntryPointIndex >= Module.GetNumEntryPoints())
	{
		return nullptr;
	}

	for (const MIR::FInstruction* Output : Module.GetEntryPoint(EntryPointIndex).Outputs)
	{
		if (const FMaterialOutputInfo* Info = FindOutputInfo(Module, Output))
		{
			if (Info->Property == Property)
			{
				if (OutStage)
				{
					*OutStage = Stage;
				}
				return Output->As<MIR::FRootOutput>();
			}
		}
	}

	return nullptr;
}

const MIR::FRootOutput* FindCustomOutput(const MIR::FModule& Module, FStringView FunctionName, int32 OutputIndex, MIR::EStage* OutStage)
{
	if (FunctionName.IsEmpty() || OutputIndex < 0)
	{
		return nullptr;
	}

	const TConstArrayView<FMaterialCustomOutputGroup> Groups = GetCustomOutputGroups(Module);
	const TConstArrayView<FMaterialCustomOutput> Outputs = GetCustomOutputs(Module);
	if (Groups.IsEmpty() || Outputs.IsEmpty())
	{
		return nullptr;
	}

	const FStringView Stripped = FunctionName.StartsWith(TEXTVIEW("Get"), ESearchCase::CaseSensitive) ? FunctionName.RightChop(3) : FStringView();
	const FMaterialCustomOutputGroup* Group = Algo::FindByPredicate(Groups, [&](const FMaterialCustomOutputGroup& G) { return G.Name == FunctionName; });
	if (!Group && !Stripped.IsEmpty())
	{
		Group = Algo::FindByPredicate(Groups, [&](const FMaterialCustomOutputGroup& G) { return G.Name == Stripped; });
	}
	if (!Group)
	{
		return nullptr;
	}

	const int32 End = FMath::Min(Group->CustomOutputInstructionsBegin + Group->NumEmittedOutputs, Outputs.Num());
	for (int32 i = Group->CustomOutputInstructionsBegin; i < End; ++i)
	{
		const FMaterialCustomOutput& Candidate = Outputs[i];
		if (Candidate.Index == OutputIndex)
		{
			if (OutStage)
			{
				*OutStage = (Candidate.Frequency == EMaterialOutputFrequency::PerVertex) ? MIR::Stage_Vertex : MIR::Stage_Pixel;
			}
			return Candidate.Output;
		}
	}

	return nullptr;
}

UObject* GetReferencedTextureObject(const MIR::FModule& Module, const MIR::FValue* Value, const UMaterialInterface* MaterialInterface)
{
	if (!Value)
	{
		return nullptr;
	}

	const FMaterialModuleData* ModuleData = Module.UserData().Get<FMaterialModuleData>();
	const MIR::FValue* UnderlyingValue = Value->GetUnderlyingValue();
	const MIR::FValue* TextureUniform = GetTextureUniformValue(MIR::FValueRef(const_cast<MIR::FValue*>(UnderlyingValue)));
	if (TextureUniform)
	{
		TextureUniform = TextureUniform->GetUnderlyingValue();
	}

	// Texture-derived primitive uniforms (e.g. TextureSize, TexelSize) record their owning texture uniform in Sources.
	if ((!TextureUniform || !TextureUniform->GetTextureObject()) && ModuleData && UnderlyingValue->IsA(MIR::VK_PrimitiveUniformRef))
	{
		if (const FMaterialUniformSource* Source = ModuleData->FindUniformSource(UnderlyingValue))
		{
			TextureUniform = Source->Owner ? Source->Owner->GetUnderlyingValue() : nullptr;
		}
	}

	UObject* DefaultTexture = TextureUniform ? TextureUniform->GetTextureObject() : nullptr;
	if (!DefaultTexture)
	{
		return nullptr;
	}

	if (ModuleData)
	{
		const UMaterialInterface* EffectiveMaterial = MaterialInterface ? MaterialInterface : ModuleData->MaterialInterface;
		if (EffectiveMaterial)
		{
			if (const FMaterialUniformSource* Source = ModuleData->FindUniformSource(TextureUniform))
			{
				if (!Source->ParameterInfo.Name.IsNone())
				{
					UTexture* OverriddenTexture = nullptr;
					if (EffectiveMaterial->GetTextureParameterValue(Source->ParameterInfo, OverriddenTexture, /*bOveriddenOnly=*/true) && OverriddenTexture)
					{
						return OverriddenTexture;
					}

					FMaterialParameterMetadata FontMetadata;
					if (EffectiveMaterial->GetParameterValue(EMaterialParameterType::Font, Source->ParameterInfo, FontMetadata, EMaterialGetParameterValueFlags::CheckInstanceOverrides)
						&& FontMetadata.Value.Font.Value
						&& FontMetadata.Value.Font.Value->Textures.IsValidIndex(FontMetadata.Value.Font.Page)
						&& FontMetadata.Value.Font.Value->Textures[FontMetadata.Value.Font.Page])
					{
						return FontMetadata.Value.Font.Value->Textures[FontMetadata.Value.Font.Page].Get();
					}
				}
			}
		}
	}

	return DefaultTexture;
}

static bool ContainsName(TConstArrayView<const FLazyName*> Table, FName Name)
{
	for (const FLazyName* Entry : Table)
	{
		if (Name == *Entry)
		{
			return true;
		}
	}
	return false;
}

static bool IsLocalBoundsBuiltin(FName Name)
{
	static const FLazyName* const Builtins[] = {
		&MaterialBuiltins::ObjectLocalBoundsHalf,
		&MaterialBuiltins::ObjectLocalBoundsFull,
		&MaterialBuiltins::ObjectLocalBoundsMin,
		&MaterialBuiltins::ObjectLocalBoundsMax,
		&MaterialBuiltins::InstanceLocalBoundsHalf,
		&MaterialBuiltins::InstanceLocalBoundsFull,
		&MaterialBuiltins::InstanceLocalBoundsMin,
		&MaterialBuiltins::InstanceLocalBoundsMax,
		&MaterialBuiltins::PreSkinnedLocalBoundsHalf,
		&MaterialBuiltins::PreSkinnedLocalBoundsFull,
		&MaterialBuiltins::PreSkinnedLocalBoundsMin,
		&MaterialBuiltins::PreSkinnedLocalBoundsMax,
	};
	return ContainsName(Builtins, Name);
}

static bool IsWorldSpaceBuiltin(FName Name)
{
	static const FLazyName* const Builtins[] = {
		&MaterialBuiltins::ObjectOrientation,
		&MaterialBuiltins::ObjectRadius,
		&MaterialBuiltins::ObjectBounds,
	};
	return ContainsName(Builtins, Name);
}

static bool IsCoordinateTransformBuiltin(FName Name)
{
	static const FLazyName* const Builtins[] = {
		&MaterialBuiltins::TangentToWorld,
		&MaterialBuiltins::PreViewTranslation,
		&MaterialBuiltins::LocalToWorldDF,
		&MaterialBuiltins::WorldToLocal,
		&MaterialBuiltins::WorldToLocalDF,
		&MaterialBuiltins::TranslatedWorldToCameraView,
		&MaterialBuiltins::TranslatedWorldToView,
		&MaterialBuiltins::CameraViewToTranslatedWorld,
		&MaterialBuiltins::ViewToTranslatedWorld,
		&MaterialBuiltins::WorldToParticle,
		&MaterialBuiltins::ParticleToWorld,
		&MaterialBuiltins::ParticleToWorldDirect,
		&MaterialBuiltins::WorldToParticleDirect,
		&MaterialBuiltins::WorldToInstance,
		&MaterialBuiltins::WorldToInstanceDF,
		&MaterialBuiltins::InstanceToWorld,
		&MaterialBuiltins::InstanceToWorldDF,
	};
	return ContainsName(Builtins, Name);
}

static bool IsCoordinateTransformSimpleHLSL(FStringView Code)
{
	return Code.StartsWith(TEXTVIEW("TransformLocalPositionTo")) || Code.StartsWith(TEXTVIEW("TransformLocalVectorTo")) || Code.StartsWith(TEXTVIEW("TransformTo")) || Code.StartsWith(TEXTVIEW("GetPeriodicWorldOrigin"));
}

static const MIR::FValue* SelectDefaultRuntimeSwitchArm(const MIR::FBranch* Branch)
{
	const MIR::FValue* Condition = Branch ? Branch->ConditionArg : nullptr;
	if (!Condition)
	{
		return nullptr;
	}

	if (const Private::FBuiltinExtern* Builtin = Condition->AsExternDefinition<Private::FBuiltinExtern>())
	{
		if (Builtin->Name == MaterialBuiltins::ShadowReplace || Builtin->Name == MaterialBuiltins::ReflectionCapturePassSwitch)
		{
			return Branch->FalseArg;
		}
	}
	else if (const MIR::FExternSimpleHLSL* SimpleHLSL = Condition->AsExternDefinition<MIR::FExternSimpleHLSL>())
	{
		const FStringView Code(SimpleHLSL->CodeHLSL ? SimpleHLSL->CodeHLSL : TEXT(""));
		if (Code == FStringView(Private::GIReplaceStateHLSL) || Code == FStringView(Private::RayTracingQualitySwitchHLSL))
		{
			return Branch->FalseArg;
		}
	}

	return nullptr;
}

static void RecordEstimatedTextureSamples(FMaterialAnalysisResult& OutResult, MIR::EStage Stage, int32 NumSamples)
{
	if (NumSamples <= 0)
	{
		return;
	}

	if (Stage == MIR::Stage_Vertex)
	{
		OutResult.EstimatedNumTextureSamplesVS = static_cast<uint16>(FMath::Min<int32>(MAX_uint16, OutResult.EstimatedNumTextureSamplesVS + NumSamples));
	}
	else if (Stage == MIR::Stage_Pixel)
	{
		OutResult.EstimatedNumTextureSamplesPS = static_cast<uint16>(FMath::Min<int32>(MAX_uint16, OutResult.EstimatedNumTextureSamplesPS + NumSamples));
	}
}

const FLazyName DefineWorldPosNoOffsets(TEXT("NEEDS_WORLD_POSITION_EXCLUDING_SHADER_OFFSETS"));
const FLazyName DefineInterpolateVertexColor(TEXT("INTERPOLATE_VERTEX_COLOR"));
const FLazyName DefineUsesTransformVector(TEXT("USES_TRANSFORM_VECTOR"));
const FLazyName DefineUsesAOMaterialMask(TEXT("USES_AO_MATERIAL_MASK"));
const FLazyName DefineLightmapUVAccess(TEXT("LIGHTMAP_UV_ACCESS"));

static void AnalyzeValueSubgraph(const MIR::FModule& Module, const MIR::FValue* RootValue, MIR::EStage RootStage, EMaterialProperty Property, FMaterialAnalysisResult& OutResult, FMaterialPrimitiveDataUsage& OutPrimitiveData, const FMaterialAnalysisOptions& Options)
{
	if (!RootValue)
	{
		return;
	}

	if (Property == MP_ShadingModel)
	{
		if (const MIR::FConstant* Const = RootValue->As<MIR::FConstant>())
		{
			if (Const->Type.IsInteger() && Const->Integer >= 0 && Const->Integer < MSM_NUM)
			{
				OutResult.ShadingModels.AddShadingModel(static_cast<EMaterialShadingModel>(Const->Integer));
			}
		}
	}

	const FMaterialModuleData* ModuleData = Module.UserData().Get<FMaterialModuleData>();
	const bool bCompatibilityMode = !ModuleData || ModuleData->bCompatibilityMode;
	auto Visitor = [&OutResult, &OutPrimitiveData, bCompatibilityMode](const MIR::FValue* Value, MIR::EStage Stage)
	{
		switch (Value->Kind)
		{
			case MIR::VK_TextureRead:
				RecordEstimatedTextureSamples(OutResult, Stage, 1);
				return true;

			case MIR::VK_Call:
			{
				const MIR::FCall* Call = static_cast<const MIR::FCall*>(Value);
				if (Call->Function && Call->Function->Kind == MIR::FFunctionKind::HLSL)
				{
					const MIR::FFunctionHLSL* FuncHLSL = static_cast<const MIR::FFunctionHLSL*>(Call->Function);
					if (UE::String::FindFirst(FuncHLSL->Code, TEXTVIEW("GetPrimitiveData(Parameters).LocalObjectBounds")) != INDEX_NONE)
					{
						OutPrimitiveData.bUsesLocalBounds = true;
					}
				}
				return true;
			}

			case MIR::VK_Extern:
				break;

			default:
				return true;
		}

		const MIR::FExtern* Extern = static_cast<const MIR::FExtern*>(Value);

		const MIR::FExternInfo Info = Extern->GetInfo();
		RecordEstimatedTextureSamples(OutResult, Stage, Info.EstimatedTextureSamples);

		if (EnumHasAnyFlags(Info.GraphProperties, MIR::EGraphProperties::ReadsPixelNormal))
		{
			OutResult.bRequiresVertexData = true;
		}
		else if (const FMaterialEmitter::FExternFromInlineDecl* InlineDecl = Value->AsExternDefinition<FMaterialEmitter::FExternFromInlineDecl>())
		{
			if (InlineDecl->Decl && EnumHasAnyFlags(InlineDecl->Decl->GraphProperties, MIR::EGraphProperties::ReadsPixelNormal))
			{
				OutResult.bRequiresVertexData = true;
			}
		}

		if (const Private::FTexCoord* TexCoord = Value->AsExternDefinition<Private::FTexCoord>())
		{
			if (TexCoord->Index >= 0)
			{
				OutResult.TextureCoordinates.PadToNum(TexCoord->Index + 1, false);
				OutResult.TextureCoordinates[TexCoord->Index] = true;
			}
		}
		else if (const Private::FShadingModelExtern* ShadingModel = Value->AsExternDefinition<Private::FShadingModelExtern>())
		{
			if (ShadingModel->Id < MSM_NUM)
			{
				OutResult.ShadingModels.AddShadingModel(ShadingModel->Id);
			}
		}
		else if (Value->AsExternDefinition<Private::FWorldPosition>())
		{
			OutResult.bRequiresWorldPosition = true;
			OutResult.bRequiresVertexData = true;
		}
		else if (const Private::FLocalPosition* LocalPos = Value->AsExternDefinition<Private::FLocalPosition>())
		{
			OutResult.bRequiresVertexData = true;
			// Legacy FHLSLMaterialTranslator::LocalPosition evaluated WorldPosition() for pixel-stage analytic derivatives,
			// which marked bRequiresWorldPosition even with offsets included.
			if ((!LocalPos->bIncludeOffsets || bCompatibilityMode) && Stage != MIR::Stage_Vertex)
			{
				OutResult.bRequiresWorldPosition = true;
			}
		}
		else if (Value->AsExternDefinition<Private::FActorAndObjectPositionExtern>())
		{
			OutPrimitiveData.bUsesWorldSpaceData = true;
		}
		else if (Value->AsExternDefinition<Private::FCustomPrimitiveExtern>())
		{
			OutPrimitiveData.bUsesCustomPrimitiveData = true;
		}
		else if (const Private::FBuiltinExtern* Builtin = Value->AsExternDefinition<Private::FBuiltinExtern>())
		{
			if (Builtin->Declaration)
			{
				// Do not filter vertex-data environment defines by Stage: builtins like VertexColor/VertexNormal/VertexTangent
				// only declare Pixel|Compute interpolator defines, yet still depend on mesh vertex data when read in Stage_Vertex
				// (e.g. via a VertexInterpolator or CustomizedUV).
				for (const FMaterialExternalCodeEnvironmentDefine& EnvDefine : Builtin->Declaration->EnvironmentDefines)
				{
					if (EnvDefine.Name == DefineWorldPosNoOffsets)
					{
						OutResult.bRequiresWorldPosition = true;
						OutResult.bRequiresVertexData = true;
					}
					else if (EnvDefine.Name == DefineInterpolateVertexColor || EnvDefine.Name == DefineUsesTransformVector || EnvDefine.Name == DefineUsesAOMaterialMask || EnvDefine.Name == DefineLightmapUVAccess)
					{
						OutResult.bRequiresVertexData = true;
					}
				}
			}

			if (Builtin->Name == MaterialBuiltins::TangentToWorld && Stage != MIR::Stage_Vertex)
			{
				OutResult.bRequiresVertexData = true;
			}

			if (IsLocalBoundsBuiltin(Builtin->Name))
			{
				OutPrimitiveData.bUsesLocalBounds = true;
			}
			if (IsWorldSpaceBuiltin(Builtin->Name))
			{
				OutPrimitiveData.bUsesWorldSpaceData = true;
			}
			if (IsCoordinateTransformBuiltin(Builtin->Name))
			{
				OutPrimitiveData.bUsesCoordinateTransform = true;
			}
		}
		else if (const MIR::FExternSimpleHLSL* SimpleHLSL = Value->AsExternDefinition<MIR::FExternSimpleHLSL>())
		{
			if (SimpleHLSL->CodeHLSL && IsCoordinateTransformSimpleHLSL(SimpleHLSL->CodeHLSL))
			{
				OutPrimitiveData.bUsesCoordinateTransform = true;
			}
		}

		return true;
	};

	if (Options.bDefaultRuntimeSwitchBranchesOnly)
	{
		WalkValueSubgraph(Module, RootValue, RootStage, Visitor, FSelectBranchArmFn(SelectDefaultRuntimeSwitchArm));
	}
	else
	{
		WalkValueSubgraph(Module, RootValue, RootStage, Visitor);
	}
}


void AnalyzeMaterialProperty(const MIR::FModule& Module, EMaterialProperty Property, FMaterialAnalysisResult& OutResult, FMaterialPrimitiveDataUsage* OutPrimitiveData, const FMaterialAnalysisOptions& Options)
{
	OutResult = FMaterialAnalysisResult();
	FMaterialPrimitiveDataUsage LocalPrimitiveData;
	FMaterialPrimitiveDataUsage& PrimitiveData = OutPrimitiveData ? *OutPrimitiveData : LocalPrimitiveData;
	PrimitiveData = FMaterialPrimitiveDataUsage();

	MIR::EStage Stage = MIR::Stage_Pixel;
	if (const MIR::FRootOutput* Output = FindPropertyOutput(Module, Property, &Stage))
	{
		AnalyzeValueSubgraph(Module, Output->Arg, Stage, Property, OutResult, PrimitiveData, Options);
	}
}

void AnalyzeMaterialCustomOutput(const MIR::FModule& Module, FStringView FunctionName, int32 OutputIndex, FMaterialAnalysisResult& OutResult, FMaterialPrimitiveDataUsage* OutPrimitiveData, const FMaterialAnalysisOptions& Options)
{
	OutResult = FMaterialAnalysisResult();
	FMaterialPrimitiveDataUsage LocalPrimitiveData;
	FMaterialPrimitiveDataUsage& PrimitiveData = OutPrimitiveData ? *OutPrimitiveData : LocalPrimitiveData;
	PrimitiveData = FMaterialPrimitiveDataUsage();

	MIR::EStage Stage = MIR::Stage_Pixel;
	if (const MIR::FRootOutput* Output = FindCustomOutput(Module, FunctionName, OutputIndex, &Stage))
	{
		AnalyzeValueSubgraph(Module, Output->Arg, Stage, MP_CustomOutput, OutResult, PrimitiveData, Options);
	}
}

bool IsTextureReferencedByProperty(const MIR::FModule& Module, EMaterialProperty Property, const UTexture* Texture, const UMaterialInterface* MaterialInterface)
{
	if (!Texture)
	{
		return false;
	}

	if (Property == MP_MaterialAttributes)
	{
		for (int32 PropertyIndex = 0; PropertyIndex < MP_MAX; ++PropertyIndex)
		{
			const EMaterialProperty ConcreteProperty = static_cast<EMaterialProperty>(PropertyIndex);
			if (ConcreteProperty != MP_MaterialAttributes && ConcreteProperty != MP_CustomOutput && IsTextureReferencedByProperty(Module, ConcreteProperty, Texture, MaterialInterface))
			{
				return true;
			}
		}
		return false;
	}

	const FMaterialModuleData* ModuleData = Module.UserData().Get<FMaterialModuleData>();
	const UMaterialInterface* EffectiveMaterial = MaterialInterface ? MaterialInterface : (ModuleData ? ModuleData->MaterialInterface : nullptr);

	bool bFound = false;
	WalkMaterialProperty(Module, Property, [&Module, ModuleData, EffectiveMaterial, MaterialInterface, Texture, &bFound](const MIR::FValue* Value, MIR::EStage)
	{
		if (GetReferencedTextureObject(Module, Value, MaterialInterface) == Texture)
		{
			bFound = true;
			return false;
		}

		if (const MIR::FTextureCollectionUniformRef* CollectionRef = Value->As<MIR::FTextureCollectionUniformRef>())
		{
			const UTextureCollection* EffectiveCollection = CollectionRef->TextureCollection;
			if (ModuleData && EffectiveMaterial)
			{
				if (const FMaterialUniformSource* Source = ModuleData->FindUniformSource(CollectionRef))
				{
					if (!Source->ParameterInfo.Name.IsNone())
					{
						FMaterialParameterMetadata CollectionMetadata;
						if (EffectiveMaterial->GetParameterValue(EMaterialParameterType::TextureCollection, Source->ParameterInfo, CollectionMetadata, EMaterialGetParameterValueFlags::CheckInstanceOverrides) && CollectionMetadata.Value.TextureCollection)
						{
							EffectiveCollection = CollectionMetadata.Value.TextureCollection;
						}
					}
				}
			}
			if (EffectiveCollection)
			{
				for (const TObjectPtr<UTexture>& Member : EffectiveCollection->Textures)
				{
					if (Member.Get() == Texture)
					{
						bFound = true;
						return false;
					}
				}
			}
		}

		return true;
	});

	return bFound;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
