// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimReader.h"

#include "Async/ParallelFor.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CString.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/Class.h"
#include "UnrealUSDWrapper.h"
#include "USDAnimCurveAdapter.h"
#include "USDAnimSchema.h"
#include "USDAnimTypes.h"
#include "USDAnimValidator.h"
#include "USDCurvesConversion.h"
#include "USDCurvesKeys.h"
#include "USDMemory.h"

#if USE_USD_SDK
#include "USDTypesConversion.h"

#include "USDIncludesStart.h"
#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/quatd.h"
#include "pxr/base/gf/vec2f.h"
#include "pxr/base/gf/vec2i.h"
#include "pxr/base/gf/vec3d.h"
#include "pxr/base/tf/token.h"
#include "pxr/base/vt/array.h"
#include "pxr/base/vt/dictionary.h"
#include "pxr/base/vt/value.h"
#include "pxr/usd/sdf/layer.h"
#include "pxr/usd/sdf/path.h"
#include "pxr/usd/sdf/primSpec.h"
#include "pxr/usd/sdf/schema.h"
#include "pxr/usd/sdf/types.h"
#include "pxr/usd/usd/attribute.h"
#include "pxr/usd/usd/prim.h"
#include "pxr/usd/usd/relationship.h"
#include "pxr/usd/usd/resolveInfo.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usd/timeCode.h"
#include "pxr/usd/usdGeom/xformOp.h"
#include "USDIncludesEnd.h"

#include <string>
#include <vector>
#endif // USE_USD_SDK

namespace UE::SequencerAnimUSD
{
#if USE_USD_SDK
	namespace ReaderPrivate
	{
		FString ToString(const std::string& String)
		{
			return UsdToUnreal::ConvertString(String);
		}

		FString PrimPath(const pxr::UsdPrim& Prim)
		{
			return ToString(Prim.GetPath().GetString());
		}

		bool HasApi(const pxr::UsdPrim& Prim, const char* SchemaName)
		{
			return Prim && Prim.HasAPI(pxr::TfToken(SchemaName));
		}

		bool HasTargetApi(const pxr::UsdPrim& Prim, const char* Instance)
		{
			return Prim && Prim.HasAPI(pxr::TfToken(Schema::TargetAPI), pxr::TfToken(Instance));
		}

		/** True when the attribute has an authored default, whatever its keys and fallback. */
		bool HasAuthoredDefault(const pxr::UsdAttribute& Attribute)
		{
			return Attribute && Attribute.GetResolveInfo(pxr::UsdTimeCode::Default()).GetSource() == pxr::UsdResolveInfoSourceDefault;
		}

		/** True when the layer's customLayerData holds a SequencerAnimUSD header. */
		bool HasHeader(const pxr::SdfLayerHandle& Layer)
		{
			const pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
			const pxr::VtValue* HeaderValue = CustomLayerData.GetValueAtPath(Schema::HeaderDictionary);
			return HeaderValue && HeaderValue->IsHolding<pxr::VtDictionary>();
		}

		/**
		 * The stage itself when its root layer has the header or no layer has one. Otherwise a stage whose root is an in-memory layer
		 * with the metadata of the strongest sublayer that has the header, over the stage's root layer.
		 */
		pxr::UsdStageRefPtr RootAtHeaderLayer(const pxr::UsdStageRefPtr& Stage)
		{
			const pxr::SdfLayerHandle FileLayer = Stage->GetRootLayer();
			if (HasHeader(FileLayer))
			{
				return Stage;
			}
			const bool bIncludeSessionLayers = false;
			for (const pxr::SdfLayerHandle& Layer : Stage->GetLayerStack(bIncludeSessionLayers))
			{
				if (!HasHeader(Layer))
				{
					continue;
				}
				const pxr::SdfLayerRefPtr RootLayer = pxr::SdfLayer::CreateAnonymous("SequencerAnimUSD.usda");
				const pxr::SdfPrimSpecHandle HeaderMetadata = Layer->GetPseudoRoot();
				const pxr::SdfPrimSpecHandle RootMetadata = RootLayer->GetPseudoRoot();
				for (const pxr::TfToken& Key : HeaderMetadata->ListInfoKeys())
				{
					if (Key != pxr::SdfFieldKeys->SubLayers && Key != pxr::SdfFieldKeys->SubLayerOffsets)
					{
						RootMetadata->SetInfo(Key, HeaderMetadata->GetInfo(Key));
					}
				}
				RootLayer->InsertSubLayerPath(FileLayer->GetIdentifier());
				return pxr::UsdStage::Open(RootLayer, pxr::UsdStage::LoadAll);
			}
			return Stage;
		}

		/** Where a target's relationship points in the file. */
		struct FTargetIndices
		{
			int32 Character = INDEX_NONE;
			int32 Component = INDEX_NONE;
			int32 Track = INDEX_NONE;
		};

		/** A curve channel whose keys are read after the structure, in parallel. */
		struct FCurveJob
		{
			pxr::UsdAttribute Attribute;
			FUSDAnimChannel* Channel = nullptr;
		};

		/** Reads one stage into an FUSDAnimFile. Every method runs inside the caller's FScopedUsdAllocs. */
		class FStageReader
		{
		public:
			FStageReader(const pxr::UsdStageRefPtr& InStage, FUSDAnimFile& InFile, FUSDAnimMessages& InMessages)
				: Stage(InStage)
				, File(InFile)
				, Messages(InMessages)
				, StageInfo(InStage)
			{
			}

			bool Read()
			{
				const int32 NumErrorsBefore = Messages.Errors.Num();
				File = FUSDAnimFile();
				if (!ReadHeaderData(Stage->GetRootLayer()->GetCustomLayerData(), File.Header, Messages))
				{
					return false;
				}
				Mapping = MakeTimeMapping(File.Header.TickResolution, File.Header.DisplayRate);

				pxr::UsdPrim Root = Stage->GetDefaultPrim();
				if (!HasApi(Root, Schema::SequenceAPI))
				{
					Messages.Errors.Add(TEXT("The file's default prim isn't a SequencerAnimUSD root prim (SequencerAnimSequenceAPI)."));
					return false;
				}
				File.Header.SequencePath = GetString(Root, Schema::SequencePath);
				File.Header.SequenceName = GetString(Root, Schema::SequenceName);

				const pxr::UsdPrim SequenceScope = Root.GetChild(pxr::TfToken(Schema::SequencerPrim));
				ReadLayers(SequenceScope);
				const pxr::UsdPrim GlobalTimeWarp = SequenceScope ? SequenceScope.GetChild(pxr::TfToken(Schema::TimeWarpPrim)) : pxr::UsdPrim();
				if (HasApi(GlobalTimeWarp, Schema::TimeWarpAPI))
				{
					File.bHasGlobalTimeWarp = true;
					ReadTimeWarp(GlobalTimeWarp, File.GlobalTimeWarp);
				}

				TArray<pxr::UsdPrim> CharacterPrims = FindCharacterPrims(Root);
				IndexTargets(CharacterPrims);
				File.Characters.SetNum(CharacterPrims.Num());
				for (int32 CharacterIndex = 0; CharacterIndex < CharacterPrims.Num(); ++CharacterIndex)
				{
					ReadCharacter(CharacterPrims[CharacterIndex], CharacterIndex, File.Characters[CharacterIndex]);
				}

				ReadCurves();
				return Messages.Errors.Num() == NumErrorsBefore;
			}

			static bool ReadHeaderData(const pxr::VtDictionary& CustomLayerData, FUSDAnimHeader& OutHeader, FUSDAnimMessages& OutMessages)
			{
				const pxr::VtValue* HeaderValue = CustomLayerData.GetValueAtPath(Schema::HeaderDictionary);
				if (!HeaderValue || !HeaderValue->IsHolding<pxr::VtDictionary>())
				{
					OutMessages.Errors.Add(TEXT("The file has no SequencerAnimUSD header (customLayerData.sequencerAnim)."));
					return false;
				}
				const pxr::VtDictionary& Data = HeaderValue->UncheckedGet<pxr::VtDictionary>();

				OutHeader = FUSDAnimHeader();
				OutHeader.FormatVersion = GetEntryString(Data, Schema::HeaderFormatVersion);
				const int32 Major = FCString::Atoi(*OutHeader.FormatVersion);
				if (OutHeader.FormatVersion.IsEmpty() || Major > FormatVersionMajor)
				{
					OutMessages.Errors.Add(FString::Printf(TEXT("The file's format version '%s' is newer than this reader (%d.%d)."), *OutHeader.FormatVersion, FormatVersionMajor, FormatVersionMinor));
					return false;
				}

				OutHeader.EngineVersion = GetEntryString(Data, Schema::HeaderEngineVersion);
				OutHeader.EngineChangelist = GetEntry<int>(Data, Schema::HeaderEngineChangelist, 0);
				OutHeader.Tool = GetEntryString(Data, Schema::HeaderTool);
				FDateTime::ParseIso8601(*GetEntryString(Data, Schema::HeaderDateCreated), OutHeader.DateCreated);
				FDateTime::ParseIso8601(*GetEntryString(Data, Schema::HeaderDateModified), OutHeader.DateModified);
				OutHeader.User = GetEntryString(Data, Schema::HeaderUser);
				OutHeader.Machine = GetEntryString(Data, Schema::HeaderMachine);
				OutHeader.SequencePath = GetEntryString(Data, Schema::HeaderSequencePath);
				// The object name in the path; Read replaces it with the root prim's sequence name
				OutHeader.SequenceName = FPackageName::ObjectPathToObjectName(OutHeader.SequencePath);
				FGuid::Parse(GetEntryString(Data, Schema::HeaderSequenceGuid), OutHeader.SequenceGuid);
				for (const std::string& Name : GetEntry<pxr::VtArray<std::string>>(Data, Schema::HeaderCharacters, pxr::VtArray<std::string>()))
				{
					OutHeader.CharacterNames.Add(ToString(Name));
				}

				const pxr::GfVec2i DisplayRate = GetEntry<pxr::GfVec2i>(Data, Schema::HeaderDisplayRate, pxr::GfVec2i(30, 1));
				const pxr::GfVec2i TickResolution = GetEntry<pxr::GfVec2i>(Data, Schema::HeaderTickResolution, pxr::GfVec2i(24000, 1));
				const pxr::GfVec2i PlaybackRange = GetEntry<pxr::GfVec2i>(Data, Schema::HeaderPlaybackRange, pxr::GfVec2i(0, 0));
				const pxr::GfVec2i ExportRange = GetEntry<pxr::GfVec2i>(Data, Schema::HeaderExportRange, pxr::GfVec2i(0, 0));
				OutHeader.DisplayRate = FFrameRate(DisplayRate[0], DisplayRate[1]);
				OutHeader.TickResolution = FFrameRate(TickResolution[0], TickResolution[1]);
				OutHeader.PlaybackStart = PlaybackRange[0];
				OutHeader.PlaybackEnd = PlaybackRange[1];
				OutHeader.ExportStart = ExportRange[0];
				OutHeader.ExportEnd = ExportRange[1];
				OutHeader.BakeStartFrame = GetEntry<int>(Data, Schema::HeaderBakeStartFrame, 0);
				// The validator reports these out of range; the read uses the nearest valid value
				OutHeader.BakeFrameStep = FMath::Max(1, GetEntry<int>(Data, Schema::HeaderBakeFrameStep, 1));
				OutHeader.BakeFrameCount = FMath::Max(0, GetEntry<int>(Data, Schema::HeaderBakeFrameCount, 0));

				if (!OutHeader.TickResolution.IsValid() || !OutHeader.DisplayRate.IsValid() || OutHeader.TickResolution.Numerator <= 0 || OutHeader.DisplayRate.Numerator <= 0)
				{
					OutMessages.Errors.Add(TEXT("The file's header has an invalid display rate or tick resolution."));
					return false;
				}
				return true;
			}

		private:
			template<typename ValueType>
			static ValueType GetEntry(const pxr::VtDictionary& Data, const char* Key, const ValueType& Default)
			{
				const pxr::VtDictionary::const_iterator Entry = Data.find(Key);
				return Entry != Data.end() && Entry->second.IsHolding<ValueType>() ? Entry->second.UncheckedGet<ValueType>() : Default;
			}

			static FString GetEntryString(const pxr::VtDictionary& Data, const char* Key)
			{
				return ToString(GetEntry<std::string>(Data, Key, std::string()));
			}

			template<typename ValueType>
			static bool GetValue(const pxr::UsdPrim& Prim, const std::string& Name, ValueType& OutValue)
			{
				const pxr::UsdAttribute Attribute = Prim.GetAttribute(pxr::TfToken(Name));
				return Attribute && Attribute.Get(&OutValue);
			}

			static FString GetString(const pxr::UsdPrim& Prim, const std::string& Name)
			{
				std::string Value;
				return GetValue(Prim, Name, Value) ? ToString(Value) : FString();
			}

			static TArray<FString> GetStringArray(const pxr::UsdPrim& Prim, const std::string& Name)
			{
				TArray<FString> Result;
				pxr::VtArray<std::string> Values;
				if (GetValue(Prim, Name, Values))
				{
					for (const std::string& Value : Values)
					{
						Result.Add(ToString(Value));
					}
				}
				return Result;
			}

			static FGuid GetGuid(const pxr::UsdPrim& Prim, const std::string& Name)
			{
				FGuid Guid;
				FGuid::Parse(GetString(Prim, Name), Guid);
				return Guid;
			}

			static bool GetBool(const pxr::UsdPrim& Prim, const std::string& Name, bool Default)
			{
				bool Value = Default;
				return GetValue(Prim, Name, Value) ? Value : Default;
			}

			static int32 GetInt(const pxr::UsdPrim& Prim, const std::string& Name, int32 Default)
			{
				int Value = Default;
				return GetValue(Prim, Name, Value) ? Value : Default;
			}

			static double GetDouble(const pxr::UsdPrim& Prim, const std::string& Name, double Default)
			{
				double Value = Default;
				return GetValue(Prim, Name, Value) ? Value : Default;
			}

			static float GetFloat(const pxr::UsdPrim& Prim, const std::string& Name, float Default)
			{
				float Value = Default;
				return GetValue(Prim, Name, Value) ? Value : Default;
			}

			static FVector GetVector(const pxr::UsdPrim& Prim, const std::string& Name, const FVector& Default)
			{
				pxr::GfVec3d Value;
				return GetValue(Prim, Name, Value) ? FVector(Value[0], Value[1], Value[2]) : Default;
			}

			static FQuat GetQuat(const pxr::UsdPrim& Prim, const std::string& Name)
			{
				pxr::GfQuatd Value;
				if (!GetValue(Prim, Name, Value))
				{
					return FQuat::Identity;
				}
				const pxr::GfVec3d& Imaginary = Value.GetImaginary();
				return FQuat(Imaginary[0], Imaginary[1], Imaginary[2], Value.GetReal());
			}

			static FUSDAnimAxisFilter GetAxisFilter(const pxr::UsdPrim& Prim, const std::string& Name)
			{
				FUSDAnimAxisFilter Filter;
				pxr::VtArray<bool> Axes;
				if (GetValue(Prim, Name, Axes) && Axes.size() == 3)
				{
					Filter.bX = Axes[0];
					Filter.bY = Axes[1];
					Filter.bZ = Axes[2];
				}
				return Filter;
			}

			template<typename EnumType>
			EnumType GetEnum(const pxr::UsdPrim& Prim, const std::string& Name, EnumType Default)
			{
				pxr::TfToken Token;
				if (!GetValue(Prim, Name, Token) || Token.IsEmpty())
				{
					return Default;
				}
				const int64 Value = StaticEnum<EnumType>()->GetValueByNameString(UTF8_TO_TCHAR(Token.GetText()));
				if (Value == INDEX_NONE)
				{
					Messages.Warnings.Add(FString::Printf(TEXT("%s.%s has the unknown value '%s'"), *PrimPath(Prim), UTF8_TO_TCHAR(Name.c_str()), UTF8_TO_TCHAR(Token.GetText())));
					return Default;
				}
				return static_cast<EnumType>(Value);
			}

			TArray<pxr::UsdPrim> FindCharacterPrims(const pxr::UsdPrim& Root)
			{
				TArray<pxr::UsdPrim> Result;
				if (!File.Header.CharacterNames.IsEmpty())
				{
					// A character listed twice is read once, as the validator warns
					TSet<FString> ReadNames;
					for (const FString& Name : File.Header.CharacterNames)
					{
						bool bAlreadyRead = false;
						ReadNames.Add(Name, &bAlreadyRead);
						if (bAlreadyRead)
						{
							continue;
						}
						const pxr::UsdPrim Prim = Root.GetChild(UnrealToUsd::ConvertToken(*Name).Get());
						if (HasApi(Prim, Schema::CharacterAPI))
						{
							Result.Add(Prim);
						}
						else
						{
							Messages.Errors.Add(FString::Printf(TEXT("The header lists character '%s', but there is no such character prim."), *Name));
						}
					}
					return Result;
				}

				for (const pxr::UsdPrim& Child : Root.GetChildren())
				{
					if (HasApi(Child, Schema::CharacterAPI))
					{
						Result.Add(Child);
						File.Header.CharacterNames.Add(ToString(Child.GetName().GetString()));
					}
				}
				return Result;
			}

			/** The component scopes of a character, in file order, with each one's public prim. */
			static void FindComponents(const pxr::UsdPrim& CharacterPrim, TArray<pxr::UsdPrim>& OutScopes, TArray<pxr::UsdPrim>& OutPublicPrims)
			{
				const pxr::UsdPrim SequencerScope = CharacterPrim.GetChild(pxr::TfToken(Schema::SequencerPrim));
				if (!SequencerScope)
				{
					return;
				}
				for (const pxr::UsdPrim& Scope : SequencerScope.GetChildren())
				{
					OutScopes.Add(Scope);
					OutPublicPrims.Add(Scope.GetName() == CharacterPrim.GetName() ? CharacterPrim : CharacterPrim.GetChild(Scope.GetName()));
				}
			}

			static TArray<pxr::UsdPrim> ChildrenWithApi(const pxr::UsdPrim& Prim, const char* SchemaName)
			{
				TArray<pxr::UsdPrim> Result;
				if (Prim)
				{
					for (const pxr::UsdPrim& Child : Prim.GetChildren())
					{
						if (HasApi(Child, SchemaName))
						{
							Result.Add(Child);
						}
					}
				}
				return Result;
			}

			/** Maps the character, component and rig track prims to their indices, so targets can point at any character. */
			void IndexTargets(const TArray<pxr::UsdPrim>& CharacterPrims)
			{
				for (int32 CharacterIndex = 0; CharacterIndex < CharacterPrims.Num(); ++CharacterIndex)
				{
					const pxr::UsdPrim& CharacterPrim = CharacterPrims[CharacterIndex];
					TargetIndices.Add(PrimPath(CharacterPrim), { CharacterIndex, INDEX_NONE, INDEX_NONE });

					TArray<pxr::UsdPrim> Scopes;
					TArray<pxr::UsdPrim> PublicPrims;
					FindComponents(CharacterPrim, Scopes, PublicPrims);
					for (int32 ComponentIndex = 0; ComponentIndex < Scopes.Num(); ++ComponentIndex)
					{
						if (PublicPrims[ComponentIndex])
						{
							TargetIndices.Add(PrimPath(PublicPrims[ComponentIndex]), { CharacterIndex, ComponentIndex, INDEX_NONE });
						}
						const TArray<pxr::UsdPrim> Tracks = ChildrenWithApi(Scopes[ComponentIndex], Schema::TrackAPI);
						for (int32 TrackIndex = 0; TrackIndex < Tracks.Num(); ++TrackIndex)
						{
							TargetIndices.Add(PrimPath(Tracks[TrackIndex]), { CharacterIndex, ComponentIndex, TrackIndex });
						}
					}
				}
			}

			void ReadLayers(const pxr::UsdPrim& SequenceScope)
			{
				if (!SequenceScope)
				{
					return;
				}
				for (const pxr::UsdPrim& Prim : ChildrenWithApi(SequenceScope.GetChild(pxr::TfToken(Schema::AnimLayersPrim)), Schema::LayerAPI))
				{
					FUSDAnimLayer& AnimLayer = File.Layers.AddDefaulted_GetRef();
					AnimLayer.Name = GetString(Prim, Schema::Name);
					AnimLayer.Index = GetInt(Prim, Schema::LayerIndex, 0);
					AnimLayer.Type = GetEnum(Prim, Schema::Type, EUSDAnimLayerType::Additive);
					AnimLayer.bActive = GetBool(Prim, Schema::Active, true);
					AnimLayer.bLocked = GetBool(Prim, Schema::Locked, false);
					AnimLayer.Weight = GetDouble(Prim, Schema::Weight, 1.0);
					AnimLayer.bKeyed = GetBool(Prim, Schema::LayerKeyed, false);
					LayerIndices.Add(PrimPath(Prim), File.Layers.Num() - 1);
				}
			}

			void ReadCharacter(const pxr::UsdPrim& Prim, int32 CharacterIndex, FUSDAnimCharacter& OutCharacter)
			{
				OutCharacter.BindingGuid = GetGuid(Prim, Schema::BindingGuid);
				OutCharacter.BindingName = GetString(Prim, Schema::BindingName);
				OutCharacter.bSpawnable = GetBool(Prim, Schema::BindingSpawnable, false);
				OutCharacter.BindingTags = GetStringArray(Prim, Schema::BindingTags);
				OutCharacter.ActorLabel = GetString(Prim, Schema::ActorLabel);
				OutCharacter.ActorName = GetString(Prim, Schema::ActorName);
				OutCharacter.ActorClassPath = GetString(Prim, Schema::ActorClass);
				const pxr::TfToken TransformOp = pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform);
				OutCharacter.BakedTransforms = ReadTransforms(Prim.GetAttribute(TransformOp));

				TArray<pxr::UsdPrim> Scopes;
				TArray<pxr::UsdPrim> PublicPrims;
				FindComponents(Prim, Scopes, PublicPrims);
				OutCharacter.Components.SetNum(Scopes.Num());
				for (int32 ComponentIndex = 0; ComponentIndex < Scopes.Num(); ++ComponentIndex)
				{
					FUSDAnimComponent& Component = OutCharacter.Components[ComponentIndex];
					const pxr::UsdPrim& PublicPrim = PublicPrims[ComponentIndex];
					const bool bActorRoot = PublicPrim == Prim;
					if (HasApi(PublicPrim, Schema::ComponentAPI))
					{
						Component.BindingGuid = GetGuid(PublicPrim, Schema::BindingGuid);
						Component.Name = GetString(PublicPrim, Schema::Name);
						Component.ClassPath = GetString(PublicPrim, Schema::Class);
						Component.Kind = GetEnum(PublicPrim, Schema::Kind, bActorRoot ? EUSDAnimComponentKind::ActorRoot : EUSDAnimComponentKind::SceneComponent);
						Component.SkeletalMeshPath = GetString(PublicPrim, Schema::SkeletalMesh);
						Component.SkeletonPath = GetString(PublicPrim, Schema::Skeleton);
						if (!bActorRoot)
						{
							Component.BakedTransforms = ReadTransforms(PublicPrim.GetAttribute(TransformOp));
						}
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("Component scope %s has no component prim with SequencerAnimComponentAPI"), *PrimPath(Scopes[ComponentIndex])));
						Component.Name = ToString(Scopes[ComponentIndex].GetName().GetString());
						Component.Kind = bActorRoot ? EUSDAnimComponentKind::ActorRoot : EUSDAnimComponentKind::SceneComponent;
						Component.BindingGuid = bActorRoot ? OutCharacter.BindingGuid : FGuid();
					}

					const TArray<pxr::UsdPrim> TrackPrims = ChildrenWithApi(Scopes[ComponentIndex], Schema::TrackAPI);
					Component.Tracks.SetNum(TrackPrims.Num());
					for (int32 TrackIndex = 0; TrackIndex < TrackPrims.Num(); ++TrackIndex)
					{
						ReadTrack(TrackPrims[TrackIndex], Component.Tracks[TrackIndex]);
					}
					for (const pxr::UsdPrim& BakedPrim : ChildrenWithApi(PublicPrim, Schema::BakedControlsAPI))
					{
						ReadBakedRig(BakedPrim, CharacterIndex, ComponentIndex, Component.BakedRigs.AddDefaulted_GetRef());
					}
				}
			}

			void ReadTrack(const pxr::UsdPrim& Prim, FUSDAnimTrack& OutTrack)
			{
				OutTrack.Kind = GetEnum(Prim, Schema::Kind, EUSDAnimTrackKind::ControlRig);
				OutTrack.DisplayName = GetString(Prim, Schema::DisplayName);
				OutTrack.bEvalDisabled = GetBool(Prim, Schema::EvalDisabled, false);
				OutTrack.PriorityOrder = GetInt(Prim, Schema::PriorityOrder, 0);
				if (OutTrack.Kind == EUSDAnimTrackKind::ControlRig)
				{
					FUSDAnimRigIdentity& Rig = OutTrack.Rig;
					Rig.Asset = GetString(Prim, Schema::RigAsset);
					Rig.ClassPath = GetString(Prim, Schema::RigClass);
					Rig.VariantGuid = GetGuid(Prim, Schema::RigVariantGuid);
					Rig.VariantTags = GetStringArray(Prim, Schema::RigVariantTags);
					Rig.bLayered = GetBool(Prim, Schema::RigLayered, false);
					Rig.bModular = GetBool(Prim, Schema::RigModular, false);
					Rig.bNative = GetBool(Prim, Schema::RigNative, false);
					Rig.TrackIndex = GetInt(Prim, Schema::RigTrackIndex, 0);
					Rig.ControlCount = GetInt(Prim, Schema::RigControlCount, 0);
					Rig.ControlsHash = GetString(Prim, Schema::RigControlsHash);
				}

				const TArray<pxr::UsdPrim> SectionPrims = ChildrenWithApi(Prim, Schema::SectionAPI);
				OutTrack.Sections.SetNum(SectionPrims.Num());
				for (int32 SectionIndex = 0; SectionIndex < SectionPrims.Num(); ++SectionIndex)
				{
					ReadSection(SectionPrims[SectionIndex], OutTrack.Kind, OutTrack.Sections[SectionIndex]);
				}
			}

			void ReadSection(const pxr::UsdPrim& Prim, EUSDAnimTrackKind TrackKind, FUSDAnimSection& OutSection)
			{
				OutSection.RowIndex = GetInt(Prim, Schema::RowIndex, 0);
				OutSection.RowDisplayName = GetString(Prim, Schema::RowDisplayName);
				OutSection.bActive = GetBool(Prim, Schema::Active, true);
				OutSection.bRowEvalDisabled = GetBool(Prim, Schema::RowEvalDisabled, false);
				OutSection.bLocked = GetBool(Prim, Schema::Locked, false);
				OutSection.BlendType = GetEnum(Prim, Schema::BlendType, EMovieSceneBlendType::Absolute);
				OutSection.CompletionMode = GetEnum(Prim, Schema::CompletionMode, EMovieSceneCompletionMode::ProjectDefault);
				int Start = 0;
				OutSection.bHasStart = GetValue(Prim, Schema::RangeStart, Start);
				OutSection.Start = Start;
				int End = 0;
				OutSection.bHasEnd = GetValue(Prim, Schema::RangeEnd, End);
				OutSection.End = End;
				OutSection.PreRoll = GetInt(Prim, Schema::PreRoll, 0);
				OutSection.PostRoll = GetInt(Prim, Schema::PostRoll, 0);
				OutSection.EaseIn = GetInt(Prim, Schema::EaseIn, 0);
				OutSection.EaseOut = GetInt(Prim, Schema::EaseOut, 0);
				OutSection.bEaseInManual = GetBool(Prim, Schema::EaseInManual, false);
				OutSection.bEaseOutManual = GetBool(Prim, Schema::EaseOutManual, false);
				OutSection.EaseInFunction = GetString(Prim, Schema::EaseInFunction);
				OutSection.EaseOutFunction = GetString(Prim, Schema::EaseOutFunction);
				int TransformMask = 0;
				OutSection.bHasTransformMask = GetValue(Prim, Schema::TransformMask, TransformMask);
				OutSection.TransformMask = TransformMask;
				OutSection.bQuaternionInterpolation = GetBool(Prim, Schema::QuaternionInterpolation, false);

				const pxr::UsdAttribute Weight = Prim.GetAttribute(pxr::TfToken(Schema::Weight));
				if (Weight && Weight.IsAuthored())
				{
					OutSection.bHasWeight = true;
					ReadChannel(Weight, OutSection.Weight);
				}

				const pxr::UsdRelationship LayerRelationship = Prim.GetRelationship(pxr::TfToken(Schema::Layer));
				pxr::SdfPathVector LayerTargets;
				if (LayerRelationship && LayerRelationship.GetTargets(&LayerTargets) && !LayerTargets.empty())
				{
					if (const int32* LayerIndex = LayerIndices.Find(ToString(LayerTargets[0].GetString())))
					{
						OutSection.LayerIndex = *LayerIndex;
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("%s points at anim layer %s, which isn't in the file"), *PrimPath(Prim), UTF8_TO_TCHAR(LayerTargets[0].GetText())));
					}
				}

				ReadChannels(Prim, OutSection.Channels);

				const pxr::UsdPrim TimeWarp = Prim.GetChild(pxr::TfToken(Schema::TimeWarpPrim));
				if (HasApi(TimeWarp, Schema::TimeWarpAPI))
				{
					OutSection.bHasTimeWarp = true;
					ReadTimeWarp(TimeWarp, OutSection.TimeWarp);
				}

				const TArray<pxr::UsdPrim> ControlPrims = ChildrenWithApi(Prim.GetChild(pxr::TfToken(Schema::ControlsPrim)), Schema::ControlAPI);
				OutSection.Controls.SetNum(ControlPrims.Num());
				for (int32 ControlIndex = 0; ControlIndex < ControlPrims.Num(); ++ControlIndex)
				{
					ReadControl(ControlPrims[ControlIndex], OutSection.Controls[ControlIndex]);
				}
				ReadSectionTimecode(Prim, ControlPrims, OutSection);

				const TArray<pxr::UsdPrim> ConstraintPrims = ChildrenWithApi(Prim.GetChild(pxr::TfToken(Schema::ConstraintsPrim)), Schema::ConstraintAPI);
				OutSection.Constraints.SetNum(ConstraintPrims.Num());
				for (int32 ConstraintIndex = 0; ConstraintIndex < ConstraintPrims.Num(); ++ConstraintIndex)
				{
					ReadConstraint(ConstraintPrims[ConstraintIndex], OutSection.Constraints[ConstraintIndex]);
				}

				if (TrackKind == EUSDAnimTrackKind::Attach || HasApi(Prim, Schema::AttachSectionAPI))
				{
					FUSDAnimAttach& Attach = OutSection.Attach;
					Attach.AttachLocationRule = GetEnum(Prim, Schema::AttachLocationRule, EUSDAnimAttachRule::KeepRelative);
					Attach.AttachRotationRule = GetEnum(Prim, Schema::AttachRotationRule, EUSDAnimAttachRule::KeepRelative);
					Attach.AttachScaleRule = GetEnum(Prim, Schema::AttachScaleRule, EUSDAnimAttachRule::KeepRelative);
					Attach.DetachLocationRule = GetEnum(Prim, Schema::DetachLocationRule, EUSDAnimDetachRule::KeepRelative);
					Attach.DetachRotationRule = GetEnum(Prim, Schema::DetachRotationRule, EUSDAnimDetachRule::KeepRelative);
					Attach.DetachScaleRule = GetEnum(Prim, Schema::DetachScaleRule, EUSDAnimDetachRule::KeepRelative);
					if (HasTargetApi(Prim, Schema::ParentInstance))
					{
						ReadTarget(Prim, Schema::ParentInstance, Attach.Parent);
					}
				}
			}

			void ReadControl(const pxr::UsdPrim& Prim, FUSDAnimControl& OutControl)
			{
				OutControl.Name = GetString(Prim, Schema::Name);
				OutControl.ControlType = GetEnum(Prim, Schema::ControlType, ERigControlType::Transform);
				OutControl.AnimationType = GetEnum(Prim, Schema::AnimationType, ERigControlAnimationType::AnimationControl);
				OutControl.ParentName = GetString(Prim, Schema::Parent);

				pxr::TfToken Order;
				OutControl.bHasRotationOrderOverride = GetValue(Prim, Schema::RotationOrderOverride, Order) && !Order.IsEmpty();
				if (OutControl.bHasRotationOrderOverride)
				{
					OutControl.RotationOrderOverride = GetEnum(Prim, Schema::RotationOrderOverride, EEulerRotationOrder::XYZ);
				}
				OutControl.bHasAuthoredRotationOrder = GetValue(Prim, Schema::RotationOrderAuthored, Order) && !Order.IsEmpty();
				if (OutControl.bHasAuthoredRotationOrder)
				{
					OutControl.AuthoredRotationOrder = GetEnum(Prim, Schema::RotationOrderAuthored, EEulerRotationOrder::XYZ);
				}

				ReadChannels(Prim, OutControl.Channels, &OutControl.EnumPath);

				const pxr::UsdPrim SpacePrim = Prim.GetChild(pxr::TfToken(Schema::SpaceSwitchPrim));
				if (HasApi(SpacePrim, Schema::SpaceSwitchAPI))
				{
					OutControl.bHasSpaceChannel = true;
					ReadSpaceChannel(SpacePrim, OutControl.SpaceChannel);
				}
			}

			/** The authored sequencerAnim:ch:* attributes of a prim, in their property order. */
			static std::vector<pxr::UsdAttribute> ChannelAttributes(const pxr::UsdPrim& Prim)
			{
				std::vector<pxr::UsdAttribute> Attributes;
				for (const pxr::UsdProperty& Property : Prim.GetAuthoredPropertiesInNamespace(std::string(Schema::ChannelNamespace)))
				{
					if (const pxr::UsdAttribute Attribute = Prim.GetAttribute(Property.GetName()))
					{
						Attributes.push_back(Attribute);
					}
				}
				return Attributes;
			}

			/** Reads the sequencerAnim:ch:* attributes of a prim, in their property order; OutEnumPath gets the first enum path of its byte channels. */
			void ReadChannels(const pxr::UsdPrim& Prim, TArray<FUSDAnimChannel>& OutChannels, FString* OutEnumPath = nullptr)
			{
				const std::vector<pxr::UsdAttribute> Attributes = ChannelAttributes(Prim);

				// Creates every channel before reading any of them
				OutChannels.SetNum(static_cast<int32>(Attributes.size()));
				for (int32 Index = 0; Index < OutChannels.Num(); ++Index)
				{
					ReadChannel(Attributes[Index], OutChannels[Index], OutEnumPath);
				}
			}

			/** Sets the section's timecode from the first of its channels, weight, time warp curve and controls' channels that carries one. */
			void ReadSectionTimecode(const pxr::UsdPrim& Prim, const TArray<pxr::UsdPrim>& ControlPrims, FUSDAnimSection& OutSection)
			{
				std::vector<pxr::UsdAttribute> Attributes = ChannelAttributes(Prim);
				Attributes.push_back(Prim.GetAttribute(pxr::TfToken(Schema::Weight)));
				const pxr::UsdPrim TimeWarp = Prim.GetChild(pxr::TfToken(Schema::TimeWarpPrim));
				if (TimeWarp)
				{
					Attributes.push_back(TimeWarp.GetAttribute(pxr::TfToken(Schema::Curve)));
				}
				for (const pxr::UsdPrim& ControlPrim : ControlPrims)
				{
					const std::vector<pxr::UsdAttribute> ControlAttributes = ChannelAttributes(ControlPrim);
					Attributes.insert(Attributes.end(), ControlAttributes.begin(), ControlAttributes.end());
				}

				for (const pxr::UsdAttribute& Attribute : Attributes)
				{
					if (!Attribute || !Attribute.HasCustomDataKey(pxr::TfToken(UE::USDCurves::Keys::Timecode)))
					{
						continue;
					}
					const UE::USDCurves::FCurveAttributeData Data = UE::USDCurves::ReadCurveAttribute(Attribute);
					TOptional<UE::USDCurves::FCurveTimecode> Timecode;
					UE::USDCurves::FCurve Curve;
					UE::USDCurves::FDiscreteCurve Discrete;
					FString Ignored;
					if (UE::USDCurves::UsdToCurve(Data, Mapping, Curve, Ignored))
					{
						Timecode = Curve.Timecode;
					}
					else if (UE::USDCurves::UsdToDiscreteCurve(Data, Mapping, Discrete, Ignored))
					{
						Timecode = Discrete.Timecode;
					}
					if (Timecode.IsSet())
					{
						OutSection.bHasTimecode = true;
						OutSection.Timecode = Timecode->Timecode;
						return;
					}
				}
			}

			/**
			 * Reads a channel's type, and the name, default, extrapolation and keys of discrete channels. Curves are queued and read by
			 * ReadCurves once the structure is complete, so the channel must not move until then.
			 */
			void ReadChannel(const pxr::UsdAttribute& Attribute, FUSDAnimChannel& OutChannel, FString* OutEnumPath = nullptr)
			{
				const pxr::SdfValueTypeName Type = Attribute.GetTypeName();
				if (Type == pxr::SdfValueTypeNames->Double)
				{
					OutChannel.Type = EUSDAnimChannelType::Double;
				}
				else if (Type == pxr::SdfValueTypeNames->Bool)
				{
					OutChannel.Type = EUSDAnimChannelType::Bool;
				}
				else if (Type == pxr::SdfValueTypeNames->Int)
				{
					OutChannel.Type = EUSDAnimChannelType::Integer;
				}
				else if (Type == pxr::SdfValueTypeNames->UChar)
				{
					OutChannel.Type = EUSDAnimChannelType::Byte;
				}
				else if (Type == pxr::SdfValueTypeNames->Float)
				{
					OutChannel.Type = EUSDAnimChannelType::Float;
				}
				else
				{
					Messages.Warnings.Add(FString::Printf(TEXT("%s has the unsupported type %s; it is read as an empty float channel"),
						UTF8_TO_TCHAR(Attribute.GetPath().GetText()), UTF8_TO_TCHAR(Type.GetAsToken().GetText())));
					OutChannel.Type = EUSDAnimChannelType::Float;
					return;
				}

				if (OutChannel.IsCurve())
				{
					CurveJobs.push_back({ Attribute, &OutChannel });
					return;
				}

				UE::USDCurves::FDiscreteCurve Curve;
				FString Error;
				if (UE::USDCurves::UsdToDiscreteCurve(UE::USDCurves::ReadCurveAttribute(Attribute), Mapping, Curve, Error))
				{
					DiscreteCurveToChannel(Curve, Mapping, OutChannel);
					if (OutEnumPath && OutEnumPath->IsEmpty())
					{
						*OutEnumPath = Curve.EnumPath;
					}
				}
				else
				{
					Messages.Warnings.Add(FString::Printf(TEXT("%s: %s; it is read as an empty channel"), UTF8_TO_TCHAR(Attribute.GetPath().GetText()), *Error));
				}
				if (OutChannel.Name.IsEmpty())
				{
					OutChannel.Name = ToString(Attribute.GetBaseName().GetString());
				}
			}

			static FUSDAnimSpace ParseSpace(const std::string& Value)
			{
				FUSDAnimSpace Space;
				const FString String = ToString(Value);
				if (String.Equals(Schema::WorldSpace, ESearchCase::CaseSensitive))
				{
					Space.Type = EUSDAnimSpaceType::World;
				}
				else if (!String.Equals(Schema::ParentSpace, ESearchCase::CaseSensitive))
				{
					Space.Type = EUSDAnimSpaceType::ControlRig;
					if (!String.Split(TEXT("/"), &Space.ElementType, &Space.ElementName))
					{
						Space.ElementName = String;
					}
				}
				return Space;
			}

			void ReadSpaceChannel(const pxr::UsdPrim& Prim, FUSDAnimSpaceChannel& OutChannel)
			{
				const pxr::UsdAttribute Attribute = Prim.GetAttribute(pxr::TfToken(Schema::Space));
				if (!Attribute)
				{
					return;
				}
				OutChannel.bHasDefaultValue = GetBool(Prim, Schema::SpaceHasDefault, false);
				std::string Value;
				if (OutChannel.bHasDefaultValue && Attribute.Get(&Value, pxr::UsdTimeCode::Default()))
				{
					OutChannel.DefaultValue = ParseSpace(Value);
				}

				std::vector<double> Times;
				Attribute.GetTimeSamples(&Times);
				for (const double Time : Times)
				{
					if (Attribute.Get(&Value, pxr::UsdTimeCode(Time)))
					{
						OutChannel.Times.Add(FMath::RoundToInt32(Time));
						OutChannel.Values.Add(ParseSpace(Value));
					}
				}
			}

			void ReadConstraint(const pxr::UsdPrim& Prim, FUSDAnimConstraint& OutConstraint)
			{
				OutConstraint.Name = GetString(Prim, Schema::Name);
				OutConstraint.ClassPath = GetString(Prim, Schema::Class);
				OutConstraint.Type = GetEnum(Prim, Schema::Type, EUSDAnimConstraintType::Parent);
				OutConstraint.Order = GetInt(Prim, Schema::Order, 0);
				OutConstraint.EvaluationOrder = GetInt(Prim, Schema::EvaluationOrder, 0);
				OutConstraint.bMaintainOffset = GetBool(Prim, Schema::MaintainOffset, true);
				OutConstraint.bDynamicOffset = GetBool(Prim, Schema::DynamicOffset, false);
				OutConstraint.Weight = GetFloat(Prim, Schema::Weight, 1.0f);
				OutConstraint.OffsetTranslation = GetVector(Prim, Schema::OffsetTranslation, FVector::ZeroVector);
				OutConstraint.OffsetRotation = GetQuat(Prim, Schema::OffsetRotation);
				OutConstraint.OffsetScale = GetVector(Prim, Schema::OffsetScale, FVector::OneVector);
				OutConstraint.AxisFilter = GetAxisFilter(Prim, Schema::AxisFilter);
				OutConstraint.TranslationFilter = GetAxisFilter(Prim, Schema::TranslationFilter);
				OutConstraint.RotationFilter = GetAxisFilter(Prim, Schema::RotationFilter);
				OutConstraint.ScaleFilter = GetAxisFilter(Prim, Schema::ScaleFilter);
				OutConstraint.bScaling = GetBool(Prim, Schema::Scaling, false);
				OutConstraint.LookAtAxis = GetVector(Prim, Schema::LookAtAxis, FVector::XAxisVector);

				FUSDAnimChannel& Active = OutConstraint.Active;
				const pxr::UsdAttribute ActiveAttribute = Prim.GetAttribute(pxr::TfToken(Schema::Active));
				if (ActiveAttribute && ActiveAttribute.IsAuthored())
				{
					ReadChannel(ActiveAttribute, Active);
				}
				Active.Type = EUSDAnimChannelType::Bool;
				Active.bHasDefaultValue = GetBool(Prim, Schema::ActiveHasDefault, false);
				if (!Active.bHasDefaultValue)
				{
					Active.DefaultValue = 0.0;
				}
				Active.PreInfinityExtrap = ReadExtrapolationToken(Prim, Schema::ActivePreInfinity);
				Active.PostInfinityExtrap = ReadExtrapolationToken(Prim, Schema::ActivePostInfinity);

				if (HasTargetApi(Prim, Schema::ChildInstance))
				{
					ReadTarget(Prim, Schema::ChildInstance, OutConstraint.Child);
				}
				if (HasTargetApi(Prim, Schema::ParentInstance))
				{
					ReadTarget(Prim, Schema::ParentInstance, OutConstraint.Parent);
				}
			}

			static ERichCurveExtrapolation ReadExtrapolationToken(const pxr::UsdPrim& Prim, const char* Name)
			{
				ERichCurveExtrapolation Extrapolation = RCCE_Constant;
				pxr::TfToken Token;
				if (GetValue(Prim, Name, Token))
				{
					Schema::NameToExtrapolation(Token.GetText(), Extrapolation);
				}
				return Extrapolation;
			}

			void ReadTarget(const pxr::UsdPrim& Prim, const char* Instance, FUSDAnimTarget& OutTarget)
			{
				const std::string Prefix = std::string("sequencerAnim:") + Instance;
				const std::string PropertyPrefix = Prefix + ":";
				OutTarget.Kind = GetEnum(Prim, PropertyPrefix + Schema::TargetKind, EUSDAnimTargetKind::Component);
				OutTarget.BindingGuid = GetGuid(Prim, PropertyPrefix + Schema::TargetBindingGuid);
				OutTarget.BindingSpace = GetEnum(Prim, PropertyPrefix + Schema::TargetBindingSpace, EUSDAnimBindingSpace::Local);
				OutTarget.ActorLabel = GetString(Prim, PropertyPrefix + Schema::TargetActorLabel);
				OutTarget.ComponentName = GetString(Prim, PropertyPrefix + Schema::TargetComponent);
				OutTarget.SocketName = GetString(Prim, PropertyPrefix + Schema::TargetSocket);
				OutTarget.ControlRigAsset = GetString(Prim, PropertyPrefix + Schema::TargetControlRig);
				OutTarget.ControlRigTrackIndex = GetInt(Prim, PropertyPrefix + Schema::TargetControlRigTrackIndex, 0);
				OutTarget.ControlName = GetString(Prim, PropertyPrefix + Schema::TargetControl);

				const pxr::UsdRelationship Relationship = Prim.GetRelationship(pxr::TfToken(Prefix));
				pxr::SdfPathVector Targets;
				if (Relationship && Relationship.GetTargets(&Targets) && !Targets.empty())
				{
					if (const FTargetIndices* Indices = TargetIndices.Find(ToString(Targets[0].GetString())))
					{
						OutTarget.FileCharacterIndex = Indices->Character;
						OutTarget.FileComponentIndex = Indices->Component;
						OutTarget.FileTrackIndex = Indices->Track;
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("%s.%s points at %s, which isn't a character, component or Control Rig track of the file"),
							*PrimPath(Prim), UTF8_TO_TCHAR(Prefix.c_str()), UTF8_TO_TCHAR(Targets[0].GetText())));
					}
				}
			}

			void ReadTimeWarp(const pxr::UsdPrim& Prim, FUSDAnimTimeWarp& OutTimeWarp)
			{
				OutTimeWarp.Type = GetEnum(Prim, Schema::Type, EUSDAnimTimeWarpType::FixedPlayRate);
				OutTimeWarp.Variant = GetString(Prim, Schema::Variant);
				OutTimeWarp.FixedPlayRate = GetDouble(Prim, Schema::FixedPlayRate, 1.0);
				const pxr::UsdAttribute Curve = Prim.GetAttribute(pxr::TfToken(Schema::Curve));
				if (Curve && Curve.IsAuthored())
				{
					ReadChannel(Curve, OutTimeWarp.Curve);
				}
				OutTimeWarp.PlayRateAnchorMode = GetEnum(Prim, Schema::PlayRateAnchorMode, EUSDAnimPlayRateAnchorMode::SectionRelative);
				OutTimeWarp.PlayRateStartFrame = GetInt(Prim, Schema::PlayRateStartFrame, 0);
				OutTimeWarp.bMuted = GetBool(Prim, Schema::Muted, false);
			}

			void ReadBakedRig(const pxr::UsdPrim& Prim, int32 CharacterIndex, int32 ComponentIndex, FUSDAnimBakedRig& OutBakedRig)
			{
				const pxr::UsdRelationship Relationship = Prim.GetRelationship(pxr::TfToken(Schema::BakedTrack));
				pxr::SdfPathVector Targets;
				if (Relationship && Relationship.GetTargets(&Targets) && !Targets.empty())
				{
					const FTargetIndices* Indices = TargetIndices.Find(ToString(Targets[0].GetString()));
					if (Indices && Indices->Character == CharacterIndex && Indices->Component == ComponentIndex && Indices->Track != INDEX_NONE)
					{
						OutBakedRig.TrackIndex = Indices->Track;
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("%s points at %s, which isn't a Control Rig track of the same component"), *PrimPath(Prim), UTF8_TO_TCHAR(Targets[0].GetText())));
					}
				}

				OutBakedRig.ComponentTransforms = ReadTransforms(Prim.GetAttribute(pxr::TfToken(Schema::BakedComponentTransform)));

				const pxr::TfToken TransformOp = pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform);
				for (const pxr::UsdPrim& ControlPrim : ChildrenWithApi(Prim, Schema::BakedControlAPI))
				{
					FUSDAnimBakedControl& Control = OutBakedRig.Controls.AddDefaulted_GetRef();
					Control.Name = GetString(ControlPrim, Schema::Name);
					Control.ControlType = GetEnum(ControlPrim, Schema::ControlType, ERigControlType::Transform);

					pxr::VtArray<pxr::TfToken> Reasons;
					if (GetValue(ControlPrim, Schema::BakeReasons, Reasons))
					{
						for (const pxr::TfToken& Reason : Reasons)
						{
							const int64 Value = StaticEnum<EUSDAnimBakeReason>()->GetValueByNameString(UTF8_TO_TCHAR(Reason.GetText()));
							if (Value != INDEX_NONE)
							{
								Control.BakeReasons |= static_cast<int32>(Value);
							}
						}
					}

					// A control another tool wrote as a default, constant over the bake, reads as one transform or value
					std::vector<double> Times;
					const pxr::UsdAttribute Matrix = ControlPrim.GetAttribute(TransformOp);
					if (Matrix && (Matrix.GetNumTimeSamples() > 0 || HasAuthoredDefault(Matrix)))
					{
						Control.WorldTransforms = ReadTransforms(Matrix);
						continue;
					}

					const pxr::UsdAttribute Value = ControlPrim.GetAttribute(pxr::TfToken(Schema::BakedValue));
					if (Value && Value.GetTimeSamples(&Times) && !Times.empty())
					{
						Control.Values.Reserve(static_cast<int32>(Times.size()));
						// A sample that can't be read holds the one before it
						FVector2D Previous = FVector2D::ZeroVector;
						bool bHasUnreadSample = false;
						for (const double Time : Times)
						{
							FVector2D Sample = Previous;
							if (!GetBakedValue(Value, pxr::UsdTimeCode(Time), Sample))
							{
								Sample = Previous;
								bHasUnreadSample = true;
							}
							Previous = Sample;
							Control.Values.Add(Sample);
						}
						if (bHasUnreadSample)
						{
							Messages.Warnings.Add(FString::Printf(TEXT("%s has value samples that can't be read; each holds the sample before it"), *PrimPath(ControlPrim)));
						}
					}
					else if (HasAuthoredDefault(Value))
					{
						FVector2D Default = FVector2D::ZeroVector;
						if (GetBakedValue(Value, pxr::UsdTimeCode::Default(), Default))
						{
							Control.Values.Add(Default);
						}
						else
						{
							Messages.Warnings.Add(FString::Printf(TEXT("%s has a default value that can't be read"), *PrimPath(ControlPrim)));
						}
					}
				}
			}

			/** A matrix attribute's samples in Unreal space, its default alone when it has none, or nothing. */
			TArray<FTransform> ReadTransforms(const pxr::UsdAttribute& Attribute) const
			{
				TArray<FTransform> Transforms;
				if (!Attribute)
				{
					return Transforms;
				}
				std::vector<double> Times;
				Attribute.GetTimeSamples(&Times);
				if (Times.empty())
				{
					pxr::GfMatrix4d Default(1.0);
					if (HasAuthoredDefault(Attribute) && Attribute.Get(&Default, pxr::UsdTimeCode::Default()))
					{
						Transforms.Add(UsdToUnreal::ConvertMatrix(StageInfo, Default));
					}
					return Transforms;
				}
				Transforms.Reserve(static_cast<int32>(Times.size()));
				// A sample that can't be read holds the one before it
				pxr::GfMatrix4d Previous(1.0);
				bool bHasUnreadSample = false;
				for (const double Time : Times)
				{
					pxr::GfMatrix4d Sample(1.0);
					if (!Attribute.Get(&Sample, pxr::UsdTimeCode(Time)))
					{
						Sample = Previous;
						bHasUnreadSample = true;
					}
					Previous = Sample;
					Transforms.Add(UsdToUnreal::ConvertMatrix(StageInfo, Sample));
				}
				if (bHasUnreadSample)
				{
					Messages.Warnings.Add(FString::Printf(TEXT("%s.%s has samples that can't be read as a matrix; each holds the sample before it"), *PrimPath(Attribute.GetPrim()), UTF8_TO_TCHAR(Attribute.GetName().GetText())));
				}
				return Transforms;
			}

			/** A baked value sample as X (and Y for a float2); false when the sample can't be read as a baked value type. */
			static bool GetBakedValue(const pxr::UsdAttribute& Attribute, pxr::UsdTimeCode Time, FVector2D& OutValue)
			{
				pxr::VtValue Value;
				Attribute.Get(&Value, Time);
				if (Value.IsHolding<float>())
				{
					OutValue = FVector2D(Value.UncheckedGet<float>(), 0.0);
					return true;
				}
				if (Value.IsHolding<bool>())
				{
					OutValue = FVector2D(Value.UncheckedGet<bool>() ? 1.0 : 0.0, 0.0);
					return true;
				}
				if (Value.IsHolding<int>())
				{
					OutValue = FVector2D(Value.UncheckedGet<int>(), 0.0);
					return true;
				}
				if (Value.IsHolding<pxr::GfVec2f>())
				{
					const pxr::GfVec2f& Vector = Value.UncheckedGet<pxr::GfVec2f>();
					OutValue = FVector2D(Vector[0], Vector[1]);
					return true;
				}
				return false;
			}

			/** Reads the queued curve channels, then reports the ones that couldn't be read. */
			void ReadCurves()
			{
				const int32 NumJobs = static_cast<int32>(CurveJobs.size());
				TArray<FString> Errors;
				Errors.SetNum(NumJobs);
				ParallelFor(NumJobs, [&Jobs = CurveJobs, &Errors, &InMapping = Mapping](int32 Index)
				{
					FScopedUsdAllocs UsdAllocs;
					const FCurveJob& Job = Jobs[Index];
					UE::USDCurves::FCurve Curve;
					if (UE::USDCurves::UsdToCurve(UE::USDCurves::ReadCurveAttribute(Job.Attribute), InMapping, Curve, Errors[Index]))
					{
						CurveToChannel(Curve, InMapping, *Job.Channel);
					}
					if (Job.Channel->Name.IsEmpty())
					{
						Job.Channel->Name = ToString(Job.Attribute.GetBaseName().GetString());
					}
				}, Schema::IsParallelIOEnabled() ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread);

				for (int32 Index = 0; Index < NumJobs; ++Index)
				{
					if (!Errors[Index].IsEmpty())
					{
						Messages.Warnings.Add(FString::Printf(TEXT("%s: %s; it is read as an empty channel"), UTF8_TO_TCHAR(CurveJobs[Index].Attribute.GetPath().GetText()), *Errors[Index]));
					}
				}
			}

			pxr::UsdStageRefPtr Stage;
			FUSDAnimFile& File;
			FUSDAnimMessages& Messages;
			FUsdStageInfo StageInfo;
			UE::USDCurves::FTimeMapping Mapping;
			TMap<FString, FTargetIndices> TargetIndices;
			TMap<FString, int32> LayerIndices;
			std::vector<FCurveJob> CurveJobs;
		};
	}
#endif // USE_USD_SDK

	bool ReadFromStage(const UE::FUsdStage& InStage, FUSDAnimFile& OutFile, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		FString Error;
		if (!Schema::AreSchemasRegistered(Error))
		{
			OutMessages.Errors.Add(Error);
			return false;
		}

		FScopedUsdAllocs UsdAllocs;
		const pxr::UsdStageRefPtr Stage{InStage};
		if (!Stage)
		{
			OutMessages.Errors.Add(TEXT("There is no USD stage to read."));
			return false;
		}
		ReaderPrivate::FStageReader Reader(Stage, OutFile, OutMessages);
		return Reader.Read();
#else
		OutMessages.Errors.Add(TEXT("USD isn't available on this platform."));
		return false;
#endif // USE_USD_SDK
	}

	bool ReadFile(const FString& FilePath, FUSDAnimFile& OutFile, FUSDAnimMessages& OutMessages)
	{
		const UE::FUsdStage Stage = OpenFileStage(FilePath, OutMessages);
		if (!Stage)
		{
			return false;
		}

		FUSDAnimMessages Validation;
		ValidateStage(Stage, Validation);
		if (Validation.HasErrors())
		{
			OutMessages.Errors.Append(Validation.Errors);
			return false;
		}
		return ReadFromStage(Stage, OutFile, OutMessages);
	}

	UE::FUsdStage OpenFileStage(const FString& FilePath, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		if (!FPaths::FileExists(FilePath))
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("'%s' doesn't exist"), *FilePath));
			return UE::FUsdStage();
		}

		// Read straight from disk, as Interchange imports do: no stage cache, and loaded layers are reloaded
		const bool bUseStageCache = false;
		const bool bForceReloadLayersFromDisk = true;
		const UE::FUsdStage Stage = UnrealUSDWrapper::OpenStage(*FPaths::ConvertRelativePathToFull(FilePath), EUsdInitialLoadSet::LoadAll, bUseStageCache, bForceReloadLayersFromDisk);
		if (!Stage)
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("Couldn't open '%s' as a USD stage"), *FilePath));
			return Stage;
		}
		FScopedUsdAllocs UsdAllocs;
		return UE::FUsdStage(ReaderPrivate::RootAtHeaderLayer(pxr::UsdStageRefPtr(Stage)));
#else
		OutMessages.Errors.Add(TEXT("USD isn't available on this platform."));
		return UE::FUsdStage();
#endif // USE_USD_SDK
	}

	bool ReadHeader(const FString& FilePath, FUSDAnimHeader& OutHeader, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		if (!FPaths::FileExists(FilePath))
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("'%s' doesn't exist"), *FilePath));
			return false;
		}

		// Reads only the layer metadata, into a new anonymous layer
		FScopedUsdAllocs UsdAllocs;
		const bool bMetadataOnly = true;
		const pxr::SdfLayerRefPtr Layer = pxr::SdfLayer::OpenAsAnonymous(UnrealToUsd::ConvertString(*FPaths::ConvertRelativePathToFull(FilePath)).Get(), bMetadataOnly);
		if (!Layer)
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("Couldn't open '%s' as a USD layer"), *FilePath));
			return false;
		}
		if (!ReaderPrivate::HasHeader(Layer) && Layer->GetNumSubLayerPaths() > 0)
		{
			const UE::FUsdStage Stage = OpenFileStage(FilePath, OutMessages);
			return Stage && ReaderPrivate::FStageReader::ReadHeaderData(pxr::UsdStageRefPtr(Stage)->GetRootLayer()->GetCustomLayerData(), OutHeader, OutMessages);
		}
		return ReaderPrivate::FStageReader::ReadHeaderData(Layer->GetCustomLayerData(), OutHeader, OutMessages);
#else
		OutMessages.Errors.Add(TEXT("USD isn't available on this platform."));
		return false;
#endif // USE_USD_SDK
	}
}
