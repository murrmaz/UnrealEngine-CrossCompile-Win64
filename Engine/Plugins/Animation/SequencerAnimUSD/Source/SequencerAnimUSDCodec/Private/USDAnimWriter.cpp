// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimWriter.h"

#include "Algo/AllOf.h"
#include "Async/ParallelFor.h"
#include "Containers/Set.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "ReferenceSkeleton.h"
#include "UObject/Class.h"
#include "UnrealUSDWrapper.h"
#include "USDAnimCurveAdapter.h"
#include "USDAnimRigUtils.h"
#include "USDAnimSchema.h"
#include "USDAnimTypes.h"
#include "USDConversionUtils.h"
#include "USDCurvesConversion.h"
#include "USDMemory.h"
#include "UsdWrappers/SdfLayer.h"
#include "UsdWrappers/SdfPath.h"

#if USE_USD_SDK
#include "USDSkeletalDataConversion.h"
#include "USDTypesConversion.h"

#include "USDIncludesStart.h"
#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/quatd.h"
#include "pxr/base/gf/vec2f.h"
#include "pxr/base/gf/vec2i.h"
#include "pxr/base/gf/vec3d.h"
#include "pxr/base/tf/token.h"
#include "pxr/base/ts/spline.h"
#include "pxr/base/vt/array.h"
#include "pxr/base/vt/dictionary.h"
#include "pxr/base/vt/value.h"
#include "pxr/usd/kind/registry.h"
#include "pxr/usd/sdf/attributeSpec.h"
#include "pxr/usd/sdf/changeBlock.h"
#include "pxr/usd/sdf/layer.h"
#include "pxr/usd/sdf/listOp.h"
#include "pxr/usd/sdf/path.h"
#include "pxr/usd/sdf/primSpec.h"
#include "pxr/usd/sdf/proxyTypes.h"
#include "pxr/usd/sdf/relationshipSpec.h"
#include "pxr/usd/sdf/schema.h"
#include "pxr/usd/sdf/types.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usd/tokens.h"
#include "pxr/usd/usdGeom/tokens.h"
#include "pxr/usd/usdGeom/xformOp.h"
#include "pxr/usd/usdSkel/skeleton.h"
#include "USDIncludesEnd.h"

#include <string>
#include <vector>
#endif // USE_USD_SDK

namespace UE::SequencerAnimUSD
{
#if USE_USD_SDK
	namespace WriterPrivate
	{
		/** Valid, unique child prim names under one parent. */
		class FNameScope
		{
		public:
			void Reserve(const FString& Name)
			{
				Used.Add(Name);
			}

			/** Sanitizes the name, then makes it unique. */
			FString Claim(const FString& Desired, const TCHAR* Fallback)
			{
				const FString Base = UsdUtils::SanitizeUsdIdentifier(*Desired);
				return ClaimExact(Base.IsEmpty() ? FString(Fallback) : Base);
			}

			/** Makes an already valid name, such as a namespaced attribute name, unique. */
			FString ClaimExact(const FString& Base)
			{
				FString Name = Base;
				for (int32 Suffix = 1; Used.Contains(Name); ++Suffix)
				{
					Name = FString::Printf(TEXT("%s_%d"), *Base, Suffix);
				}
				Used.Add(Name);
				return Name;
			}

		private:
			TSet<FString> Used;
		};

		std::string ToUtf8(const FString& String)
		{
			return UnrealToUsd::ConvertString(*String).Get();
		}

		FString GuidToString(const FGuid& Guid)
		{
			return Guid.IsValid() ? Guid.ToString(EGuidFormats::DigitsWithHyphens) : FString();
		}

		template<typename EnumType>
		pxr::TfToken EnumToken(EnumType Value)
		{
			return UnrealToUsd::ConvertToken(*StaticEnum<EnumType>()->GetNameStringByValue(static_cast<int64>(Value))).Get();
		}

		/** Effective rotation order token: the override, else the authored order, else Default. */
		pxr::TfToken EffectiveRotationOrder(const FUSDAnimControl& Control)
		{
			if (Control.bHasRotationOrderOverride)
			{
				return EnumToken(Control.RotationOrderOverride);
			}
			if (Control.bHasAuthoredRotationOrder)
			{
				return EnumToken(Control.AuthoredRotationOrder);
			}
			return pxr::TfToken(Schema::DefaultRotationOrder);
		}

		std::string SpaceToString(const FUSDAnimSpace& Space)
		{
			switch (Space.Type)
			{
			case EUSDAnimSpaceType::World:
				return Schema::WorldSpace;
			case EUSDAnimSpaceType::ControlRig:
				return ToUtf8(Space.ElementType + TEXT("/") + Space.ElementName);
			default:
				return Schema::ParentSpace;
			}
		}

		/** Sequencer channel name to its attribute name: the control prefix is dropped and '.' becomes ':'. */
		FString ChannelAttributeName(const FString& ChannelName, const FString& ControlName)
		{
			FString Part = ChannelName;
			if (!ControlName.IsEmpty())
			{
				const FString Prefix = ControlName + TEXT(".");
				if (ChannelName.Equals(ControlName, ESearchCase::CaseSensitive))
				{
					Part.Reset();
				}
				else if (ChannelName.StartsWith(Prefix, ESearchCase::CaseSensitive))
				{
					Part = ChannelName.RightChop(Prefix.Len());
				}
			}

			TArray<FString> Elements;
			Part.ParseIntoArray(Elements, TEXT("."));
			for (FString& Element : Elements)
			{
				Element = UsdUtils::SanitizeUsdIdentifier(*Element);
			}
			Elements.RemoveAll([](const FString& Element) { return Element.IsEmpty(); });
			if (Elements.IsEmpty())
			{
				Elements.Add(Schema::SingleValueChannel);
			}
			return FString(Schema::ChannelPrefix) + FString::Join(Elements, TEXT(":"));
		}

		pxr::SdfValueTypeName ChannelValueType(EUSDAnimChannelType Type)
		{
			switch (Type)
			{
			case EUSDAnimChannelType::Double:
				return pxr::SdfValueTypeNames->Double;
			case EUSDAnimChannelType::Bool:
				return pxr::SdfValueTypeNames->Bool;
			case EUSDAnimChannelType::Integer:
				return pxr::SdfValueTypeNames->Int;
			case EUSDAnimChannelType::Byte:
				return pxr::SdfValueTypeNames->UChar;
			default:
				return pxr::SdfValueTypeNames->Float;
			}
		}

		pxr::SdfPrimSpecHandle NewPrim(const pxr::SdfPrimSpecHandle& Parent, const FString& Name, const char* TypeName)
		{
			return pxr::SdfPrimSpec::New(Parent, ToUtf8(Name), pxr::SdfSpecifierDef, TypeName);
		}

		void ApplyApiSchemas(const pxr::SdfPrimSpecHandle& Prim, const std::vector<pxr::TfToken>& Schemas)
		{
			Prim->SetInfo(pxr::UsdTokens->apiSchemas, pxr::VtValue(pxr::SdfTokenListOp::Create(Schemas)));
		}

		pxr::SdfAttributeSpecHandle NewAttribute(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const pxr::SdfValueTypeName& Type, bool bUniform, bool bCustom = false)
		{
			return pxr::SdfAttributeSpec::New(Prim, Name, Type, bUniform ? pxr::SdfVariabilityUniform : pxr::SdfVariabilityVarying, bCustom);
		}

		void SetUniform(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const pxr::SdfValueTypeName& Type, const pxr::VtValue& Value)
		{
			if (const pxr::SdfAttributeSpecHandle Attribute = NewAttribute(Prim, Name, Type, true))
			{
				Attribute->SetDefaultValue(Value);
			}
		}

		void SetString(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const FString& Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->String, pxr::VtValue(ToUtf8(Value)));
		}

		void SetToken(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const pxr::TfToken& Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->Token, pxr::VtValue(Value));
		}

		template<typename EnumType>
		void SetEnum(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, EnumType Value)
		{
			SetToken(Prim, Name, EnumToken(Value));
		}

		void SetBool(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, bool Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->Bool, pxr::VtValue(Value));
		}

		void SetInt(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, int32 Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->Int, pxr::VtValue(static_cast<int>(Value)));
		}

		void SetFloat(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, float Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->Float, pxr::VtValue(Value));
		}

		void SetDouble(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, double Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->Double, pxr::VtValue(Value));
		}

		void SetDouble3(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const FVector& Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->Double3, pxr::VtValue(pxr::GfVec3d(Value.X, Value.Y, Value.Z)));
		}

		void SetQuat(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const FQuat& Value)
		{
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->Quatd, pxr::VtValue(pxr::GfQuatd(Value.W, Value.X, Value.Y, Value.Z)));
		}

		void SetAxisFilter(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const FUSDAnimAxisFilter& Filter)
		{
			pxr::VtArray<bool> Axes(3);
			Axes[0] = Filter.bX;
			Axes[1] = Filter.bY;
			Axes[2] = Filter.bZ;
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->BoolArray, pxr::VtValue(Axes));
		}

		void SetStringArray(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const TArray<FString>& Values)
		{
			pxr::VtArray<std::string> Strings;
			Strings.reserve(Values.Num());
			for (const FString& Value : Values)
			{
				Strings.push_back(ToUtf8(Value));
			}
			SetUniform(Prim, Name, pxr::SdfValueTypeNames->StringArray, pxr::VtValue(Strings));
		}

		void SetRelationship(const pxr::SdfPrimSpecHandle& Prim, const std::string& Name, const pxr::SdfPath& Target)
		{
			if (const pxr::SdfRelationshipSpecHandle Relationship = pxr::SdfRelationshipSpec::New(Prim, Name, false))
			{
				// Explicit target list, as UsdRelationship::SetTargets authors it
				pxr::SdfTargetsProxy Targets = Relationship->GetTargetPathList();
				Targets.ClearEditsAndMakeExplicit();
				Targets.Add(Target);
			}
		}

		pxr::SdfTimeSampleMap SpaceSamples(const FUSDAnimSpaceChannel& Channel)
		{
			pxr::SdfTimeSampleMap Samples;
			for (int32 Index = 0; Index < Channel.Times.Num(); ++Index)
			{
				Samples[static_cast<double>(Channel.Times[Index])] = pxr::VtValue(SpaceToString(Channel.Values[Index]));
			}
			// Keys sharing the first time: the first one's value holds before that time, so it goes one tick earlier
			if (Channel.Times.Num() > 1 && Channel.Times[1] == Channel.Times[0])
			{
				Samples[static_cast<double>(Channel.Times[0]) - 1.0] = pxr::VtValue(SpaceToString(Channel.Values[0]));
			}
			return Samples;
		}

		/** A curve channel attribute whose spline is built after the prims are authored. */
		struct FSplineJob
		{
			pxr::SdfAttributeSpecHandle Attribute;
			const FUSDAnimChannel* Channel = nullptr;
			TOptional<UE::USDCurves::FCurveTimecode> Timecode;
		};

		struct FComponentPaths
		{
			pxr::SdfPath Public;
			pxr::SdfPath SequencerScope;
			TArray<pxr::SdfPath> Tracks;
		};

		struct FCharacterPaths
		{
			pxr::SdfPath Prim;
			TArray<FComponentPaths> Components;
		};

		/** A baked attribute whose samples are set after the prims are authored: a control, or a rig's component transforms. */
		struct FBakedJob
		{
			pxr::SdfAttributeSpecHandle Attribute;
			const FUSDAnimBakedControl* Control = nullptr;
			const TArray<FTransform>* Transforms = nullptr;
		};

		pxr::TfToken BakedAttributeName(ERigControlType ControlType)
		{
			return IsTransformControl(ControlType) ? pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform) : pxr::TfToken(Schema::BakedValue);
		}

		pxr::SdfValueTypeName BakedValueType(ERigControlType ControlType)
		{
			switch (ControlType)
			{
			case ERigControlType::Bool:
				return pxr::SdfValueTypeNames->Bool;
			case ERigControlType::Integer:
				return pxr::SdfValueTypeNames->Int;
			case ERigControlType::Vector2D:
				return pxr::SdfValueTypeNames->Float2;
			default:
				return pxr::SdfValueTypeNames->Float;
			}
		}

		/** Time code, in ticks, of a baked sample. */
		double BakeTimeCode(const FUSDAnimHeader& Header, int32 SampleIndex)
		{
			return Header.GetBakeTime(SampleIndex).AsDecimal();
		}

		int32 NumBakedSamples(const FUSDAnimBakedControl& Control)
		{
			return IsTransformControl(Control.ControlType) ? Control.WorldTransforms.Num() : Control.Values.Num();
		}

		pxr::SdfTimeSampleMap BakedControlSamples(const FUSDAnimBakedControl& Control, const FUSDAnimHeader& Header, const FUsdStageInfo& StageInfo)
		{
			pxr::SdfTimeSampleMap Samples;
			if (IsTransformControl(Control.ControlType))
			{
				for (int32 Index = 0; Index < Control.WorldTransforms.Num(); ++Index)
				{
					Samples[BakeTimeCode(Header, Index)] = pxr::VtValue(UnrealToUsd::ConvertTransform(StageInfo, Control.WorldTransforms[Index]));
				}
				return Samples;
			}

			for (int32 Index = 0; Index < Control.Values.Num(); ++Index)
			{
				const FVector2D& Value = Control.Values[Index];
				pxr::VtValue Sample;
				switch (Control.ControlType)
				{
				case ERigControlType::Bool:
					Sample = pxr::VtValue(Value.X != 0.0);
					break;
				case ERigControlType::Integer:
					Sample = pxr::VtValue(static_cast<int>(Value.X));
					break;
				case ERigControlType::Vector2D:
					Sample = pxr::VtValue(pxr::GfVec2f(static_cast<float>(Value.X), static_cast<float>(Value.Y)));
					break;
				default:
					Sample = pxr::VtValue(static_cast<float>(Value.X));
					break;
				}
				Samples[BakeTimeCode(Header, Index)] = Sample;
			}
			return Samples;
		}

		bool IsConstant(const TArray<FTransform>& Transforms)
		{
			return Algo::AllOf(Transforms, [&Transforms](const FTransform& Transform)
			{
				return Transform.Equals(Transforms[0], 0.0);
			});
		}

		pxr::SdfTimeSampleMap TransformSamples(const TArray<FTransform>& Transforms, const FUSDAnimHeader& Header, const FUsdStageInfo& StageInfo)
		{
			pxr::SdfTimeSampleMap Samples;
			for (int32 Index = 0; Index < Transforms.Num(); ++Index)
			{
				Samples[BakeTimeCode(Header, Index)] = pxr::VtValue(UnrealToUsd::ConvertTransform(StageInfo, Transforms[Index]));
			}
			return Samples;
		}

		/** Builds the samples of the baked attributes in parallel, then sets them; constant component transforms become a default. */
		void SetBakedSamples(const TArray<FBakedJob>& Jobs, const FUSDAnimHeader& Header, const FUsdStageInfo& StageInfo, FUSDAnimMessages& Messages)
		{
			TArray<pxr::SdfTimeSampleMap> Samples;
			Samples.SetNum(Jobs.Num());
			ParallelFor(Jobs.Num(), [&Jobs, &Samples, &Header, &StageInfo](int32 Index)
			{
				FScopedUsdAllocs UsdAllocs;
				const FBakedJob& Job = Jobs[Index];
				if (Job.Control)
				{
					Samples[Index] = BakedControlSamples(*Job.Control, Header, StageInfo);
				}
				else if (Job.Transforms && !IsConstant(*Job.Transforms))
				{
					Samples[Index] = TransformSamples(*Job.Transforms, Header, StageInfo);
				}
			}, Schema::IsParallelIOEnabled() ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread);

			for (int32 Index = 0; Index < Jobs.Num(); ++Index)
			{
				const FBakedJob& Job = Jobs[Index];
				if (Job.Transforms)
				{
					if (Job.Transforms->IsEmpty())
					{
						continue;
					}
					if (Samples[Index].empty())
					{
						Job.Attribute->SetDefaultValue(pxr::VtValue(UnrealToUsd::ConvertTransform(StageInfo, (*Job.Transforms)[0])));
					}
					else
					{
						Job.Attribute->SetInfo(pxr::SdfFieldKeys->TimeSamples, pxr::VtValue(Samples[Index]));
					}
					continue;
				}

				const FUSDAnimBakedControl& Control = *Job.Control;
				Job.Attribute->SetInfo(pxr::SdfFieldKeys->TimeSamples, pxr::VtValue(Samples[Index]));
				if (NumBakedSamples(Control) != Header.BakeFrameCount)
				{
					Messages.Warnings.Add(FString::Printf(TEXT("Baked control '%s' has %d samples for %d baked frames"), *Control.Name, NumBakedSamples(Control), Header.BakeFrameCount));
				}
			}
		}

		/** Authors an FUSDAnimFile into a layer with the Sdf API. Every method runs inside the caller's FScopedUsdAllocs. */
		class FLayerWriter
		{
		public:
			FLayerWriter(const FUSDAnimFile& InFile, const pxr::SdfLayerHandle& InLayer, const FUsdStageInfo& InStageInfo, const FWriteOptions& InOptions, FStageLayout& InLayout, FUSDAnimMessages& InMessages)
				: File(InFile)
				, Layer(InLayer)
				, StageInfo(InStageInfo)
				, Options(InOptions)
				, Layout(InLayout)
				, Messages(InMessages)
				, Mapping(MakeTimeMapping(InFile.Header.TickResolution, InFile.Header.DisplayRate))
				, Rules(SequencerShapeRules())
			{
			}

			/** Root prim name for the file. */
			static FString RootPrimName(const FUSDAnimFile& InFile)
			{
				FNameScope Names;
				return Names.Claim(InFile.Header.SequenceName, TEXT("Sequence"));
			}

			/** Prim names of the characters that were written, in file order. */
			const TArray<FString>& GetCharacterNames() const
			{
				return WrittenCharacterNames;
			}

			void Write()
			{
				PlanPaths();
				Layout.Characters.Reset();
				Layout.Characters.SetNum(File.Characters.Num());
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					Layout.Characters[CharacterIndex].Components.SetNum(File.Characters[CharacterIndex].Components.Num());
				}

				const pxr::SdfPrimSpecHandle Root = pxr::SdfPrimSpec::New(Layer, RootPath.GetName(), pxr::SdfSpecifierDef, "Xform");
				if (!Root)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create the root prim '%s'"), UTF8_TO_TCHAR(RootPath.GetText())));
					return;
				}
				Root->SetKind(pxr::KindTokens->assembly);
				ApplyApiSchemas(Root, { pxr::TfToken(Schema::SequenceAPI) });
				SetString(Root, Schema::SequencePath, File.Header.SequencePath);
				SetString(Root, Schema::SequenceName, File.Header.SequenceName);

				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					WriteCharacter(Root, CharacterIndex);
				}
				WriteSequenceData(Root);
				WriteSplines();
				if (Options.bWriteBakedSamples)
				{
					SetBakedSamples(BakedJobs, File.Header, StageInfo, Messages);
				}
			}

		private:
			void PlanPaths()
			{
				RootPath = pxr::SdfPath::AbsoluteRootPath().AppendChild(pxr::TfToken(ToUtf8(RootPrimName(File))));

				FNameScope RootNames;
				RootNames.Reserve(Schema::SequencerPrim);
				CharacterNameScopes.SetNum(File.Characters.Num());
				ComponentNameScopes.SetNum(File.Characters.Num());
				CharacterPaths.SetNum(File.Characters.Num());
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					const FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
					const FString CharacterName = RootNames.Claim(!Character.ActorLabel.IsEmpty() ? Character.ActorLabel : Character.BindingName, TEXT("Character"));
					FCharacterPaths& Paths = CharacterPaths[CharacterIndex];
					Paths.Prim = RootPath.AppendChild(pxr::TfToken(ToUtf8(CharacterName)));
					const pxr::SdfPath SequencerScope = Paths.Prim.AppendChild(pxr::TfToken(Schema::SequencerPrim));

					FNameScope& CharacterNames = CharacterNameScopes[CharacterIndex];
					CharacterNames.Reserve(CharacterName);
					CharacterNames.Reserve(Schema::SequencerPrim);
					CharacterNames.Reserve(Schema::SkeletonPrim);
					CharacterNames.Reserve(Schema::SkelAnimationPrim);

					bool bHasActorRoot = false;
					Paths.Components.SetNum(Character.Components.Num());
					ComponentNameScopes[CharacterIndex].SetNum(Character.Components.Num());
					for (int32 ComponentIndex = 0; ComponentIndex < Character.Components.Num(); ++ComponentIndex)
					{
						const FUSDAnimComponent& Component = Character.Components[ComponentIndex];
						FComponentPaths& ComponentPaths = Paths.Components[ComponentIndex];
						FString ScopeName;
						if (Component.Kind == EUSDAnimComponentKind::ActorRoot)
						{
							if (bHasActorRoot)
							{
								Messages.Errors.Add(FString::Printf(TEXT("Character '%s' has more than one actor root component; '%s' is skipped"), *Character.ActorLabel, *Component.Name));
								continue;
							}
							bHasActorRoot = true;
							ComponentPaths.Public = Paths.Prim;
							ScopeName = CharacterName;
						}
						else
						{
							ScopeName = CharacterNames.Claim(Component.Name, TEXT("Component"));
							ComponentPaths.Public = Paths.Prim.AppendChild(pxr::TfToken(ToUtf8(ScopeName)));
							FNameScope& ComponentNames = ComponentNameScopes[CharacterIndex][ComponentIndex];
							ComponentNames.Reserve(Schema::SkeletonPrim);
							ComponentNames.Reserve(Schema::SkelAnimationPrim);
						}
						ComponentPaths.SequencerScope = SequencerScope.AppendChild(pxr::TfToken(ToUtf8(ScopeName)));

						FNameScope TrackNames;
						for (const FUSDAnimTrack& Track : Component.Tracks)
						{
							ComponentPaths.Tracks.Add(ComponentPaths.SequencerScope.AppendChild(pxr::TfToken(ToUtf8(TrackNames.Claim(TrackPrimName(Track), TEXT("Track"))))));
						}
					}
				}

				const pxr::SdfPath LayersScope = RootPath.AppendChild(pxr::TfToken(Schema::SequencerPrim)).AppendChild(pxr::TfToken(Schema::AnimLayersPrim));
				FNameScope LayerNames;
				for (const FUSDAnimLayer& AnimLayer : File.Layers)
				{
					LayerPaths.Add(LayersScope.AppendChild(pxr::TfToken(ToUtf8(LayerNames.Claim(AnimLayer.Name, TEXT("Layer"))))));
				}
			}

			static FString TrackPrimName(const FUSDAnimTrack& Track)
			{
				switch (Track.Kind)
				{
				case EUSDAnimTrackKind::Transform:
					return Schema::TransformTrackPrim;
				case EUSDAnimTrackKind::Attach:
					return Schema::AttachTrackPrim;
				default:
				{
					// Rig asset object name, without the generated class suffix
					FString RigName = FPaths::GetExtension(Track.Rig.Asset);
					RigName.RemoveFromEnd(TEXT("_C"), ESearchCase::CaseSensitive);
					if (RigName.IsEmpty())
					{
						RigName = Track.DisplayName;
					}
					return FString(Schema::ControlRigTrackPrimPrefix) + RigName;
				}
				}
			}

			void WriteCharacter(const pxr::SdfPrimSpecHandle& Root, int32 CharacterIndex)
			{
				const FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
				const FCharacterPaths& Paths = CharacterPaths[CharacterIndex];

				const pxr::SdfPrimSpecHandle Prim = pxr::SdfPrimSpec::New(Root, Paths.Prim.GetName(), pxr::SdfSpecifierDef, "Xform");
				if (!Prim)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create the prim of character '%s'"), *Character.ActorLabel));
					return;
				}
				WrittenCharacterNames.Add(UTF8_TO_TCHAR(Paths.Prim.GetName().c_str()));
				Layout.Characters[CharacterIndex].Prim = UTF8_TO_TCHAR(Paths.Prim.GetText());
				Prim->SetKind(pxr::KindTokens->component);

				const FUSDAnimComponent* ActorRoot = nullptr;
				for (int32 ComponentIndex = 0; ComponentIndex < Character.Components.Num(); ++ComponentIndex)
				{
					if (Paths.Components[ComponentIndex].Public == Paths.Prim)
					{
						ActorRoot = &Character.Components[ComponentIndex];
					}
				}

				std::vector<pxr::TfToken> Schemas = { pxr::TfToken(Schema::CharacterAPI) };
				if (ActorRoot)
				{
					Schemas.push_back(pxr::TfToken(Schema::ComponentAPI));
				}
				ApplyApiSchemas(Prim, Schemas);

				SetString(Prim, Schema::BindingGuid, GuidToString(Character.BindingGuid));
				SetString(Prim, Schema::BindingName, Character.BindingName);
				SetBool(Prim, Schema::BindingSpawnable, Character.bSpawnable);
				SetStringArray(Prim, Schema::BindingTags, Character.BindingTags);
				SetString(Prim, Schema::ActorLabel, Character.ActorLabel);
				SetString(Prim, Schema::ActorName, Character.ActorName);
				SetString(Prim, Schema::ActorClass, Character.ActorClassPath);
				if (ActorRoot)
				{
					if (ActorRoot->BindingGuid != Character.BindingGuid)
					{
						Messages.Warnings.Add(FString::Printf(TEXT("The actor root component of '%s' has a binding other than the character's; the character's is written"), *Character.ActorLabel));
					}
					WriteComponentProperties(Prim, *ActorRoot, false);
				}

				const pxr::SdfPrimSpecHandle SequencerScope = pxr::SdfPrimSpec::New(Prim, Schema::SequencerPrim, pxr::SdfSpecifierDef, "Scope");
				for (int32 ComponentIndex = 0; ComponentIndex < Character.Components.Num(); ++ComponentIndex)
				{
					if (!Paths.Components[ComponentIndex].Public.IsEmpty())
					{
						WriteComponent(Prim, SequencerScope, CharacterIndex, ComponentIndex);
					}
				}
			}

			void WriteComponentProperties(const pxr::SdfPrimSpecHandle& Prim, const FUSDAnimComponent& Component, bool bWriteBinding)
			{
				if (bWriteBinding)
				{
					SetString(Prim, Schema::BindingGuid, GuidToString(Component.BindingGuid));
				}
				SetString(Prim, Schema::Name, Component.Name);
				SetString(Prim, Schema::Class, Component.ClassPath);
				SetEnum(Prim, Schema::Kind, Component.Kind);
				SetString(Prim, Schema::SkeletalMesh, Component.SkeletalMeshPath);
				SetString(Prim, Schema::Skeleton, Component.SkeletonPath);
			}

			void WriteComponent(const pxr::SdfPrimSpecHandle& CharacterPrim, const pxr::SdfPrimSpecHandle& SequencerScope, int32 CharacterIndex, int32 ComponentIndex)
			{
				const FUSDAnimComponent& Component = File.Characters[CharacterIndex].Components[ComponentIndex];
				const FComponentPaths& Paths = CharacterPaths[CharacterIndex].Components[ComponentIndex];

				pxr::SdfPrimSpecHandle PublicPrim = CharacterPrim;
				FNameScope* PublicNames = &CharacterNameScopes[CharacterIndex];
				if (Paths.Public != CharacterPrim->GetPath())
				{
					PublicPrim = pxr::SdfPrimSpec::New(CharacterPrim, Paths.Public.GetName(), pxr::SdfSpecifierDef,
						Component.Kind == EUSDAnimComponentKind::SkeletalMesh ? "SkelRoot" : "Xform");
					if (!PublicPrim)
					{
						Messages.Errors.Add(FString::Printf(TEXT("Couldn't create the prim of component '%s'"), *Component.Name));
						return;
					}
					ApplyApiSchemas(PublicPrim, { pxr::TfToken(Schema::ComponentAPI) });
					WriteComponentProperties(PublicPrim, Component, true);
					PublicNames = &ComponentNameScopes[CharacterIndex][ComponentIndex];
				}

				FStageLayout::FComponent& ComponentLayout = Layout.Characters[CharacterIndex].Components[ComponentIndex];
				ComponentLayout.PublicPrim = UTF8_TO_TCHAR(PublicPrim->GetPath().GetText());

				const pxr::SdfPrimSpecHandle Scope = pxr::SdfPrimSpec::New(SequencerScope, Paths.SequencerScope.GetName(), pxr::SdfSpecifierDef, "Scope");
				if (!Scope)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create the Sequencer scope of component '%s'"), *Component.Name));
					return;
				}
				for (int32 TrackIndex = 0; TrackIndex < Component.Tracks.Num(); ++TrackIndex)
				{
					WriteTrack(Scope, Paths.Tracks[TrackIndex], Component.Tracks[TrackIndex]);
				}
				ComponentLayout.BakedRigPrims.SetNum(Component.BakedRigs.Num());
				ComponentLayout.BakedControlPrims.SetNum(Component.BakedRigs.Num());
				for (int32 RigIndex = 0; RigIndex < Component.BakedRigs.Num(); ++RigIndex)
				{
					WriteBakedRig(PublicPrim, *PublicNames, Paths, Component.BakedRigs[RigIndex], ComponentLayout.BakedRigPrims[RigIndex], ComponentLayout.BakedControlPrims[RigIndex]);
				}
			}

			void WriteTrack(const pxr::SdfPrimSpecHandle& Scope, const pxr::SdfPath& TrackPath, const FUSDAnimTrack& Track)
			{
				const pxr::SdfPrimSpecHandle Prim = pxr::SdfPrimSpec::New(Scope, TrackPath.GetName(), pxr::SdfSpecifierDef, "Scope");
				if (!Prim)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create the prim of track '%s'"), *Track.DisplayName));
					return;
				}
				ApplyApiSchemas(Prim, { pxr::TfToken(Schema::TrackAPI) });
				SetEnum(Prim, Schema::Kind, Track.Kind);
				SetString(Prim, Schema::DisplayName, Track.DisplayName);
				SetBool(Prim, Schema::EvalDisabled, Track.bEvalDisabled);
				SetInt(Prim, Schema::PriorityOrder, Track.PriorityOrder);
				if (Track.Kind == EUSDAnimTrackKind::ControlRig)
				{
					const FUSDAnimRigIdentity& Rig = Track.Rig;
					SetString(Prim, Schema::RigAsset, Rig.Asset);
					SetString(Prim, Schema::RigClass, Rig.ClassPath);
					SetString(Prim, Schema::RigVariantGuid, GuidToString(Rig.VariantGuid));
					SetStringArray(Prim, Schema::RigVariantTags, Rig.VariantTags);
					SetBool(Prim, Schema::RigLayered, Rig.bLayered);
					SetBool(Prim, Schema::RigModular, Rig.bModular);
					SetBool(Prim, Schema::RigNative, Rig.bNative);
					SetInt(Prim, Schema::RigTrackIndex, Rig.TrackIndex);
					SetInt(Prim, Schema::RigControlCount, Rig.ControlCount);
					SetString(Prim, Schema::RigControlsHash, Rig.ControlsHash);
				}

				for (int32 SectionIndex = 0; SectionIndex < Track.Sections.Num(); ++SectionIndex)
				{
					WriteSection(Prim, Track, SectionIndex);
				}
			}

			void WriteSection(const pxr::SdfPrimSpecHandle& TrackPrim, const FUSDAnimTrack& Track, int32 SectionIndex)
			{
				const FUSDAnimSection& Section = Track.Sections[SectionIndex];
				const FString PrimName = FString(Schema::SectionPrimPrefix) + FString::FromInt(SectionIndex);
				const pxr::SdfPrimSpecHandle Prim = NewPrim(TrackPrim, PrimName, "Scope");
				if (!Prim)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create section %d of track '%s'"), SectionIndex, *Track.DisplayName));
					return;
				}
				const TOptional<UE::USDCurves::FCurveTimecode> Timecode = SectionTimecode(Section);

				const bool bAttach = Track.Kind == EUSDAnimTrackKind::Attach;
				std::vector<pxr::TfToken> Schemas = { pxr::TfToken(Schema::SectionAPI) };
				if (bAttach)
				{
					Schemas.push_back(pxr::TfToken(Schema::AttachSectionAPI));
					Schemas.push_back(TargetInstanceToken(Schema::ParentInstance));
				}
				ApplyApiSchemas(Prim, Schemas);

				SetInt(Prim, Schema::RowIndex, Section.RowIndex);
				SetString(Prim, Schema::RowDisplayName, Section.RowDisplayName);
				SetBool(Prim, Schema::Active, Section.bActive);
				SetBool(Prim, Schema::RowEvalDisabled, Section.bRowEvalDisabled);
				SetBool(Prim, Schema::Locked, Section.bLocked);
				SetEnum(Prim, Schema::BlendType, Section.BlendType);
				SetEnum(Prim, Schema::CompletionMode, Section.CompletionMode);
				if (Section.bHasStart)
				{
					SetInt(Prim, Schema::RangeStart, Section.Start);
				}
				if (Section.bHasEnd)
				{
					SetInt(Prim, Schema::RangeEnd, Section.End);
				}
				SetInt(Prim, Schema::PreRoll, Section.PreRoll);
				SetInt(Prim, Schema::PostRoll, Section.PostRoll);
				SetInt(Prim, Schema::EaseIn, Section.EaseIn);
				SetInt(Prim, Schema::EaseOut, Section.EaseOut);
				SetBool(Prim, Schema::EaseInManual, Section.bEaseInManual);
				SetBool(Prim, Schema::EaseOutManual, Section.bEaseOutManual);
				SetString(Prim, Schema::EaseInFunction, Section.EaseInFunction);
				SetString(Prim, Schema::EaseOutFunction, Section.EaseOutFunction);
				if (Section.bHasTransformMask)
				{
					SetInt(Prim, Schema::TransformMask, Section.TransformMask);
				}
				SetBool(Prim, Schema::QuaternionInterpolation, Section.bQuaternionInterpolation);

				if (Section.bHasWeight)
				{
					WriteChannel(Prim, Schema::Weight, Section.Weight, EUSDAnimChannelType::Float, false, true, FString(), Timecode);
				}
				if (Section.LayerIndex != INDEX_NONE)
				{
					if (LayerPaths.IsValidIndex(Section.LayerIndex))
					{
						SetRelationship(Prim, Schema::Layer, LayerPaths[Section.LayerIndex]);
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("Section %d of track '%s' points at anim layer %d, which isn't in the file"), SectionIndex, *Track.DisplayName, Section.LayerIndex));
					}
				}

				std::vector<pxr::TfToken> ChannelOrder;
				FNameScope ChannelNames;
				for (const FUSDAnimChannel& Channel : Section.Channels)
				{
					const std::string AttributeName = ToUtf8(ChannelNames.ClaimExact(ChannelAttributeName(Channel.Name, FString())));
					WriteChannel(Prim, AttributeName, Channel, Channel.Type, true, true, FString(), Timecode);
					ChannelOrder.push_back(pxr::TfToken(AttributeName));
				}
				if (!ChannelOrder.empty())
				{
					Prim->SetPropertyOrder(ChannelOrder);
				}

				if (Section.bHasTimeWarp)
				{
					WriteTimeWarp(Prim, Section.TimeWarp, Timecode);
				}
				if (!Section.Controls.IsEmpty())
				{
					const pxr::SdfPrimSpecHandle ControlsScope = pxr::SdfPrimSpec::New(Prim, Schema::ControlsPrim, pxr::SdfSpecifierDef, "Scope");
					FNameScope ControlNames;
					for (const FUSDAnimControl& Control : Section.Controls)
					{
						WriteControl(ControlsScope, ControlNames.Claim(Control.Name, TEXT("Control")), Control, Timecode);
					}
				}
				if (!Section.Constraints.IsEmpty())
				{
					const pxr::SdfPrimSpecHandle ConstraintsScope = pxr::SdfPrimSpec::New(Prim, Schema::ConstraintsPrim, pxr::SdfSpecifierDef, "Scope");
					FNameScope ConstraintNames;
					for (const FUSDAnimConstraint& Constraint : Section.Constraints)
					{
						WriteConstraint(ConstraintsScope, ConstraintNames.Claim(Constraint.Name, TEXT("Constraint")), Constraint);
					}
				}
				if (bAttach)
				{
					const FUSDAnimAttach& Attach = Section.Attach;
					SetEnum(Prim, Schema::AttachLocationRule, Attach.AttachLocationRule);
					SetEnum(Prim, Schema::AttachRotationRule, Attach.AttachRotationRule);
					SetEnum(Prim, Schema::AttachScaleRule, Attach.AttachScaleRule);
					SetEnum(Prim, Schema::DetachLocationRule, Attach.DetachLocationRule);
					SetEnum(Prim, Schema::DetachRotationRule, Attach.DetachRotationRule);
					SetEnum(Prim, Schema::DetachScaleRule, Attach.DetachScaleRule);
					WriteTarget(Prim, Schema::ParentInstance, Attach.Parent);
				}
			}

			/** The timecode a section's curves carry: its timecode, at the display rate, labelling its start. */
			TOptional<UE::USDCurves::FCurveTimecode> SectionTimecode(const FUSDAnimSection& Section) const
			{
				if (!Section.bHasTimecode)
				{
					return TOptional<UE::USDCurves::FCurveTimecode>();
				}
				UE::USDCurves::FCurveTimecode Timecode;
				Timecode.Timecode = Section.Timecode;
				Timecode.Rate = File.Header.DisplayRate;
				Timecode.Seconds = UE::USDCurves::TickToSeconds(FFrameNumber(Section.Start), Mapping);
				return Timecode;
			}

			void WriteControl(const pxr::SdfPrimSpecHandle& ControlsScope, const FString& PrimName, const FUSDAnimControl& Control,
				const TOptional<UE::USDCurves::FCurveTimecode>& Timecode)
			{
				const pxr::SdfPrimSpecHandle Prim = NewPrim(ControlsScope, PrimName, "Scope");
				if (!Prim)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create the prim of control '%s'"), *Control.Name));
					return;
				}
				ApplyApiSchemas(Prim, { pxr::TfToken(Schema::ControlAPI) });
				SetString(Prim, Schema::Name, Control.Name);
				SetEnum(Prim, Schema::ControlType, Control.ControlType);
				SetEnum(Prim, Schema::AnimationType, Control.AnimationType);
				SetString(Prim, Schema::Parent, Control.ParentName);
				SetToken(Prim, Schema::RotationOrder, EffectiveRotationOrder(Control));
				if (Control.bHasRotationOrderOverride)
				{
					SetEnum(Prim, Schema::RotationOrderOverride, Control.RotationOrderOverride);
				}
				if (Control.bHasAuthoredRotationOrder)
				{
					SetEnum(Prim, Schema::RotationOrderAuthored, Control.AuthoredRotationOrder);
				}

				std::vector<pxr::TfToken> ChannelOrder;
				FNameScope ChannelNames;
				for (const FUSDAnimChannel& Channel : Control.Channels)
				{
					const std::string AttributeName = ToUtf8(ChannelNames.ClaimExact(ChannelAttributeName(Channel.Name, Control.Name)));
					WriteChannel(Prim, AttributeName, Channel, Channel.Type, true, true, Control.EnumPath, Timecode);
					ChannelOrder.push_back(pxr::TfToken(AttributeName));
				}
				if (!ChannelOrder.empty())
				{
					Prim->SetPropertyOrder(ChannelOrder);
				}

				if (Control.bHasSpaceChannel)
				{
					WriteSpaceChannel(Prim, Control);
				}
			}

			void WriteSpaceChannel(const pxr::SdfPrimSpecHandle& ControlPrim, const FUSDAnimControl& Control)
			{
				const FUSDAnimSpaceChannel& Channel = Control.SpaceChannel;
				if (Channel.Times.Num() != Channel.Values.Num())
				{
					Messages.Errors.Add(FString::Printf(TEXT("The space channel of control '%s' has %d times and %d values; it is skipped"), *Control.Name, Channel.Times.Num(), Channel.Values.Num()));
					return;
				}

				const pxr::SdfPrimSpecHandle Prim = pxr::SdfPrimSpec::New(ControlPrim, Schema::SpaceSwitchPrim, pxr::SdfSpecifierDef, "Scope");
				if (!Prim)
				{
					return;
				}
				ApplyApiSchemas(Prim, { pxr::TfToken(Schema::SpaceSwitchAPI) });
				if (const pxr::SdfAttributeSpecHandle Attribute = NewAttribute(Prim, Schema::Space, pxr::SdfValueTypeNames->String, false))
				{
					if (Channel.bHasDefaultValue)
					{
						Attribute->SetDefaultValue(pxr::VtValue(SpaceToString(Channel.DefaultValue)));
					}
					if (!Channel.Times.IsEmpty())
					{
						Attribute->SetInfo(pxr::SdfFieldKeys->TimeSamples, pxr::VtValue(SpaceSamples(Channel)));
					}
				}
				SetBool(Prim, Schema::SpaceHasDefault, Channel.bHasDefaultValue);
			}

			void WriteConstraint(const pxr::SdfPrimSpecHandle& ConstraintsScope, const FString& PrimName, const FUSDAnimConstraint& Constraint)
			{
				const pxr::SdfPrimSpecHandle Prim = NewPrim(ConstraintsScope, PrimName, "Scope");
				if (!Prim)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create the prim of constraint '%s'"), *Constraint.Name));
					return;
				}
				ApplyApiSchemas(Prim, { pxr::TfToken(Schema::ConstraintAPI), TargetInstanceToken(Schema::ChildInstance), TargetInstanceToken(Schema::ParentInstance) });
				SetString(Prim, Schema::Name, Constraint.Name);
				SetString(Prim, Schema::Class, Constraint.ClassPath);
				SetEnum(Prim, Schema::Type, Constraint.Type);
				SetInt(Prim, Schema::Order, Constraint.Order);
				SetInt(Prim, Schema::EvaluationOrder, Constraint.EvaluationOrder);
				SetBool(Prim, Schema::MaintainOffset, Constraint.bMaintainOffset);
				SetBool(Prim, Schema::DynamicOffset, Constraint.bDynamicOffset);
				SetFloat(Prim, Schema::Weight, Constraint.Weight);
				SetDouble3(Prim, Schema::OffsetTranslation, Constraint.OffsetTranslation);
				SetQuat(Prim, Schema::OffsetRotation, Constraint.OffsetRotation);
				SetDouble3(Prim, Schema::OffsetScale, Constraint.OffsetScale);
				SetAxisFilter(Prim, Schema::AxisFilter, Constraint.AxisFilter);
				SetAxisFilter(Prim, Schema::TranslationFilter, Constraint.TranslationFilter);
				SetAxisFilter(Prim, Schema::RotationFilter, Constraint.RotationFilter);
				SetAxisFilter(Prim, Schema::ScaleFilter, Constraint.ScaleFilter);
				SetBool(Prim, Schema::Scaling, Constraint.bScaling);
				SetDouble3(Prim, Schema::LookAtAxis, Constraint.LookAtAxis);

				WriteChannel(Prim, Schema::Active, Constraint.Active, EUSDAnimChannelType::Bool, false, false);
				SetBool(Prim, Schema::ActiveHasDefault, Constraint.Active.bHasDefaultValue);
				if (Constraint.Active.PreInfinityExtrap != RCCE_Constant)
				{
					SetToken(Prim, Schema::ActivePreInfinity, pxr::TfToken(Schema::ExtrapolationToName(Constraint.Active.PreInfinityExtrap)));
				}
				if (Constraint.Active.PostInfinityExtrap != RCCE_Constant)
				{
					SetToken(Prim, Schema::ActivePostInfinity, pxr::TfToken(Schema::ExtrapolationToName(Constraint.Active.PostInfinityExtrap)));
				}

				WriteTarget(Prim, Schema::ChildInstance, Constraint.Child);
				WriteTarget(Prim, Schema::ParentInstance, Constraint.Parent);
			}

			static pxr::TfToken TargetInstanceToken(const char* Instance)
			{
				return pxr::TfToken(std::string(Schema::TargetAPI) + ":" + Instance);
			}

			void WriteTarget(const pxr::SdfPrimSpecHandle& Prim, const char* Instance, const FUSDAnimTarget& Target)
			{
				const std::string Prefix = std::string("sequencerAnim:") + Instance;
				const pxr::SdfPath TargetPath = FindTargetPath(Target);
				if (!TargetPath.IsEmpty())
				{
					SetRelationship(Prim, Prefix, TargetPath);
				}
				const std::string PropertyPrefix = Prefix + ":";
				SetEnum(Prim, PropertyPrefix + Schema::TargetKind, Target.Kind);
				SetString(Prim, PropertyPrefix + Schema::TargetBindingGuid, GuidToString(Target.BindingGuid));
				SetEnum(Prim, PropertyPrefix + Schema::TargetBindingSpace, Target.BindingSpace);
				SetString(Prim, PropertyPrefix + Schema::TargetActorLabel, Target.ActorLabel);
				SetString(Prim, PropertyPrefix + Schema::TargetComponent, Target.ComponentName);
				SetString(Prim, PropertyPrefix + Schema::TargetSocket, Target.SocketName);
				SetString(Prim, PropertyPrefix + Schema::TargetControlRig, Target.ControlRigAsset);
				SetInt(Prim, PropertyPrefix + Schema::TargetControlRigTrackIndex, Target.ControlRigTrackIndex);
				SetString(Prim, PropertyPrefix + Schema::TargetControl, Target.ControlName);
			}

			/** The character, component or rig track prim of a target in this file, or an empty path. */
			pxr::SdfPath FindTargetPath(const FUSDAnimTarget& Target) const
			{
				if (!CharacterPaths.IsValidIndex(Target.FileCharacterIndex))
				{
					return pxr::SdfPath();
				}
				const FCharacterPaths& Character = CharacterPaths[Target.FileCharacterIndex];
				if (!Character.Components.IsValidIndex(Target.FileComponentIndex) || Character.Components[Target.FileComponentIndex].Public.IsEmpty())
				{
					return Character.Prim;
				}
				const FComponentPaths& Component = Character.Components[Target.FileComponentIndex];
				if (Target.Kind == EUSDAnimTargetKind::Control && Component.Tracks.IsValidIndex(Target.FileTrackIndex))
				{
					return Component.Tracks[Target.FileTrackIndex];
				}
				return Component.Public;
			}

			void WriteTimeWarp(const pxr::SdfPrimSpecHandle& Parent, const FUSDAnimTimeWarp& TimeWarp,
				const TOptional<UE::USDCurves::FCurveTimecode>& Timecode = TOptional<UE::USDCurves::FCurveTimecode>())
			{
				const pxr::SdfPrimSpecHandle Prim = pxr::SdfPrimSpec::New(Parent, Schema::TimeWarpPrim, pxr::SdfSpecifierDef, "Scope");
				if (!Prim)
				{
					return;
				}
				ApplyApiSchemas(Prim, { pxr::TfToken(Schema::TimeWarpAPI) });
				SetEnum(Prim, Schema::Type, TimeWarp.Type);
				SetString(Prim, Schema::Variant, TimeWarp.Variant);
				SetDouble(Prim, Schema::FixedPlayRate, TimeWarp.FixedPlayRate);
				if (TimeWarp.IsCurve())
				{
					WriteChannel(Prim, Schema::Curve, TimeWarp.Curve, EUSDAnimChannelType::Double, false, true, FString(), Timecode);
				}
				SetEnum(Prim, Schema::PlayRateAnchorMode, TimeWarp.PlayRateAnchorMode);
				SetInt(Prim, Schema::PlayRateStartFrame, TimeWarp.PlayRateStartFrame);
				SetBool(Prim, Schema::Muted, TimeWarp.bMuted);
			}

			/**
			 * Authors a channel attribute through USDCurves: discrete channels now, curves queued for WriteSplines. ExpectedType is the type
			 * the schema declares for the attribute; without bExtrapolationInCustomData, a discrete channel's extrapolation isn't written.
			 */
			void WriteChannel(const pxr::SdfPrimSpecHandle& Prim, const std::string& AttributeName, const FUSDAnimChannel& Channel, EUSDAnimChannelType ExpectedType, bool bCustom,
				bool bExtrapolationInCustomData = true, const FString& EnumPath = FString(),
				const TOptional<UE::USDCurves::FCurveTimecode>& Timecode = TOptional<UE::USDCurves::FCurveTimecode>())
			{
				if (Channel.Type != ExpectedType)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Channel '%s' (%s) must be a %s channel; it is skipped"), *Channel.Name, UTF8_TO_TCHAR(AttributeName.c_str()),
						*StaticEnum<EUSDAnimChannelType>()->GetNameStringByValue(static_cast<int64>(ExpectedType))));
					return;
				}
				if (!IsChannelConsistent(Channel))
				{
					Messages.Errors.Add(FString::Printf(TEXT("Channel '%s' (%s) doesn't have one entry per key in every key array; it is skipped"), *Channel.Name, UTF8_TO_TCHAR(AttributeName.c_str())));
					return;
				}

				const pxr::SdfAttributeSpecHandle Attribute = NewAttribute(Prim, AttributeName, ChannelValueType(Channel.Type), false, bCustom);
				if (!Attribute)
				{
					Messages.Errors.Add(FString::Printf(TEXT("Couldn't create attribute %s for channel '%s'"), UTF8_TO_TCHAR(AttributeName.c_str()), *Channel.Name));
					return;
				}
				if (Channel.IsCurve())
				{
					FSplineJob& Job = SplineJobs.AddDefaulted_GetRef();
					Job.Attribute = Attribute;
					Job.Channel = &Channel;
					Job.Timecode = Timecode;
					return;
				}

				UE::USDCurves::FDiscreteCurve Curve = ChannelToDiscreteCurve(Channel, Mapping, EnumPath, Timecode);
				if (!bExtrapolationInCustomData)
				{
					Curve.PreInfinity = RCCE_Constant;
					Curve.PostInfinity = RCCE_Constant;
				}
				AuthorCurveData(Attribute, UE::USDCurves::DiscreteCurveToUsd(Curve, Mapping));
			}

			/** Authors the baked controls prim and its control prims; their samples and the component transforms are queued in BakedJobs. */
			void WriteBakedRig(const pxr::SdfPrimSpecHandle& Parent, FNameScope& ParentNames, const FComponentPaths& Paths, const FUSDAnimBakedRig& BakedRig,
				FString& OutRigPrim, TArray<FString>& OutControlPrims)
			{
				const pxr::SdfPrimSpecHandle Prim = NewPrim(Parent, ParentNames.Claim(Schema::BakedControlsPrim, TEXT("Controls")), "Scope");
				if (!Prim)
				{
					return;
				}
				OutRigPrim = UTF8_TO_TCHAR(Prim->GetPath().GetText());
				ApplyApiSchemas(Prim, { pxr::TfToken(Schema::BakedControlsAPI) });
				if (Paths.Tracks.IsValidIndex(BakedRig.TrackIndex))
				{
					SetRelationship(Prim, Schema::BakedTrack, Paths.Tracks[BakedRig.TrackIndex]);
				}
				else
				{
					Messages.Warnings.Add(FString::Printf(TEXT("Baked controls point at track %d, which doesn't exist; they are written without a track"), BakedRig.TrackIndex));
				}
				if (const pxr::SdfAttributeSpecHandle ComponentTransform = NewAttribute(Prim, Schema::BakedComponentTransform, pxr::SdfValueTypeNames->Matrix4d, false))
				{
					BakedJobs.Add({ ComponentTransform, nullptr, &BakedRig.ComponentTransforms });
				}

				OutControlPrims.SetNum(BakedRig.Controls.Num());
				FNameScope ControlNames;
				for (int32 ControlIndex = 0; ControlIndex < BakedRig.Controls.Num(); ++ControlIndex)
				{
					const FUSDAnimBakedControl& Control = BakedRig.Controls[ControlIndex];
					const bool bTransform = IsTransformControl(Control.ControlType);
					const pxr::SdfPrimSpecHandle ControlPrim = NewPrim(Prim, ControlNames.Claim(Control.Name, TEXT("Control")), bTransform ? "Xform" : "Scope");
					if (!ControlPrim)
					{
						continue;
					}
					OutControlPrims[ControlIndex] = UTF8_TO_TCHAR(ControlPrim->GetPath().GetText());
					ApplyApiSchemas(ControlPrim, { pxr::TfToken(Schema::BakedControlAPI) });
					SetString(ControlPrim, Schema::Name, Control.Name);
					SetEnum(ControlPrim, Schema::ControlType, Control.ControlType);

					pxr::VtArray<pxr::TfToken> Reasons;
					for (const EUSDAnimBakeReason Reason : { EUSDAnimBakeReason::User, EUSDAnimBakeReason::RotationOrder, EUSDAnimBakeReason::Space, EUSDAnimBakeReason::Constraint })
					{
						if (Control.BakeReasons & static_cast<int32>(Reason))
						{
							Reasons.push_back(EnumToken(Reason));
						}
					}
					SetUniform(ControlPrim, Schema::BakeReasons, pxr::SdfValueTypeNames->TokenArray, pxr::VtValue(Reasons));

					if (bTransform)
					{
						pxr::VtArray<pxr::TfToken> OpOrder;
						OpOrder.push_back(pxr::UsdGeomXformOpTypes->resetXformStack);
						OpOrder.push_back(pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform));
						SetUniform(ControlPrim, pxr::UsdGeomTokens->xformOpOrder.GetString(), pxr::SdfValueTypeNames->TokenArray, pxr::VtValue(OpOrder));
					}
					const pxr::SdfValueTypeName ValueType = bTransform ? pxr::SdfValueTypeNames->Matrix4d : BakedValueType(Control.ControlType);
					if (const pxr::SdfAttributeSpecHandle Attribute = NewAttribute(ControlPrim, BakedAttributeName(Control.ControlType).GetString(), ValueType, false, !bTransform))
					{
						BakedJobs.Add({ Attribute, &Control });
					}
				}
			}

			void WriteSequenceData(const pxr::SdfPrimSpecHandle& Root)
			{
				if (File.Layers.IsEmpty() && !File.bHasGlobalTimeWarp)
				{
					return;
				}

				const pxr::SdfPrimSpecHandle SequencerScope = pxr::SdfPrimSpec::New(Root, Schema::SequencerPrim, pxr::SdfSpecifierDef, "Scope");
				if (!SequencerScope)
				{
					return;
				}
				if (!File.Layers.IsEmpty())
				{
					const pxr::SdfPrimSpecHandle LayersScope = pxr::SdfPrimSpec::New(SequencerScope, Schema::AnimLayersPrim, pxr::SdfSpecifierDef, "Scope");
					for (int32 LayerIndex = 0; LayerIndex < File.Layers.Num() && LayersScope; ++LayerIndex)
					{
						const FUSDAnimLayer& AnimLayer = File.Layers[LayerIndex];
						const pxr::SdfPrimSpecHandle Prim = pxr::SdfPrimSpec::New(LayersScope, LayerPaths[LayerIndex].GetName(), pxr::SdfSpecifierDef, "Scope");
						if (!Prim)
						{
							continue;
						}
						ApplyApiSchemas(Prim, { pxr::TfToken(Schema::LayerAPI) });
						SetString(Prim, Schema::Name, AnimLayer.Name);
						SetInt(Prim, Schema::LayerIndex, AnimLayer.Index);
						SetEnum(Prim, Schema::Type, AnimLayer.Type);
						SetBool(Prim, Schema::Active, AnimLayer.bActive);
						SetBool(Prim, Schema::Locked, AnimLayer.bLocked);
						SetDouble(Prim, Schema::Weight, AnimLayer.Weight);
						SetBool(Prim, Schema::LayerKeyed, AnimLayer.bKeyed);
					}
				}
				if (File.bHasGlobalTimeWarp)
				{
					WriteTimeWarp(SequencerScope, File.GlobalTimeWarp);
				}
			}

			/** Builds the queued curves in parallel, then authors them. */
			void WriteSplines()
			{
				const int32 NumJobs = SplineJobs.Num();
				TArray<UE::USDCurves::FCurveAttributeData> Results;
				TArray<int32> SkippedKeys;
				Results.SetNum(NumJobs);
				SkippedKeys.SetNumZeroed(NumJobs);

				ParallelFor(NumJobs, [&Jobs = SplineJobs, &Results, &SkippedKeys, &InMapping = Mapping, &InRules = Rules](int32 Index)
				{
					FScopedUsdAllocs UsdAllocs;
					const FSplineJob& Job = Jobs[Index];
					Results[Index] = UE::USDCurves::CurveToUsd(ChannelToCurve(*Job.Channel, InMapping, Job.Timecode), InMapping, InRules, &SkippedKeys[Index]);
				}, Schema::IsParallelIOEnabled() ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread);

				for (int32 Index = 0; Index < NumJobs; ++Index)
				{
					const FSplineJob& Job = SplineJobs[Index];
					AuthorCurveData(Job.Attribute, Results[Index]);
					if (SkippedKeys[Index] > 0)
					{
						Messages.Warnings.Add(FString::Printf(TEXT("Channel '%s' has %d keys at a time that a later key also has; only the last key at each time is written"), *Job.Channel->Name, SkippedKeys[Index]));
					}
				}
			}

			/** Authors what USDCurves made of a channel on its new attribute: its default, its spline or time samples, and its custom data. */
			static void AuthorCurveData(const pxr::SdfAttributeSpecHandle& Attribute, const UE::USDCurves::FCurveAttributeData& Data)
			{
				if (!Data.DefaultValue.IsEmpty())
				{
					Attribute->SetDefaultValue(Data.DefaultValue);
				}
				if (!Data.Spline.GetKnots().empty())
				{
					Attribute->SetSpline(Data.Spline);
				}
				else if (!Data.TimeSamples.empty())
				{
					Attribute->SetInfo(pxr::SdfFieldKeys->TimeSamples, pxr::VtValue(Data.TimeSamples));
				}
				Attribute->SetInfo(pxr::SdfFieldKeys->CustomData, pxr::VtValue(Data.CustomData));
			}

			const FUSDAnimFile& File;
			pxr::SdfLayerHandle Layer;
			const FUsdStageInfo& StageInfo;
			const FWriteOptions& Options;
			FStageLayout& Layout;
			FUSDAnimMessages& Messages;
			UE::USDCurves::FTimeMapping Mapping;
			UE::USDCurves::FShapeRules Rules;

			pxr::SdfPath RootPath;
			TArray<FString> WrittenCharacterNames;
			TArray<FCharacterPaths> CharacterPaths;
			TArray<pxr::SdfPath> LayerPaths;
			TArray<FNameScope> CharacterNameScopes;
			TArray<TArray<FNameScope>> ComponentNameScopes;
			TArray<FSplineJob> SplineJobs;
			TArray<FBakedJob> BakedJobs;
		};

		void WriteHeader(const pxr::UsdStageRefPtr& Stage, const FUSDAnimFile& File, const pxr::TfToken& RootName)
		{
			const FUSDAnimHeader& Header = File.Header;
			const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();

			UsdUtils::SetUsdStageUpAxis(Stage, EUsdUpAxis::ZAxis);
			UsdUtils::SetUsdStageMetersPerUnit(Stage, 0.01);
			Stage->SetTimeCodesPerSecond(Header.TickResolution.AsDecimal());
			Stage->SetFramesPerSecond(Header.DisplayRate.AsDecimal());
			Stage->SetStartTimeCode(Header.ExportStart);
			Stage->SetEndTimeCode(Header.ExportEnd);
			Layer->SetDefaultPrim(RootName);

			pxr::VtDictionary HeaderData;
			HeaderData[Schema::HeaderFormatVersion] = pxr::VtValue(ToUtf8(Header.FormatVersion));
			HeaderData[Schema::HeaderEngineVersion] = pxr::VtValue(ToUtf8(Header.EngineVersion));
			HeaderData[Schema::HeaderEngineChangelist] = pxr::VtValue(static_cast<int>(Header.EngineChangelist));
			HeaderData[Schema::HeaderTool] = pxr::VtValue(ToUtf8(Header.Tool));
			HeaderData[Schema::HeaderDateCreated] = pxr::VtValue(ToUtf8(Header.DateCreated.ToIso8601()));
			HeaderData[Schema::HeaderDateModified] = pxr::VtValue(ToUtf8(Header.DateModified.ToIso8601()));
			HeaderData[Schema::HeaderUser] = pxr::VtValue(ToUtf8(Header.User));
			HeaderData[Schema::HeaderMachine] = pxr::VtValue(ToUtf8(Header.Machine));
			HeaderData[Schema::HeaderSequencePath] = pxr::VtValue(ToUtf8(Header.SequencePath));
			HeaderData[Schema::HeaderSequenceGuid] = pxr::VtValue(ToUtf8(GuidToString(Header.SequenceGuid)));
			HeaderData[Schema::HeaderDisplayRate] = pxr::VtValue(pxr::GfVec2i(Header.DisplayRate.Numerator, Header.DisplayRate.Denominator));
			HeaderData[Schema::HeaderTickResolution] = pxr::VtValue(pxr::GfVec2i(Header.TickResolution.Numerator, Header.TickResolution.Denominator));
			HeaderData[Schema::HeaderPlaybackRange] = pxr::VtValue(pxr::GfVec2i(Header.PlaybackStart, Header.PlaybackEnd));
			HeaderData[Schema::HeaderExportRange] = pxr::VtValue(pxr::GfVec2i(Header.ExportStart, Header.ExportEnd));
			HeaderData[Schema::HeaderBakeStartFrame] = pxr::VtValue(static_cast<int>(Header.BakeStartFrame));
			HeaderData[Schema::HeaderBakeFrameStep] = pxr::VtValue(static_cast<int>(Header.BakeFrameStep));
			HeaderData[Schema::HeaderBakeFrameCount] = pxr::VtValue(static_cast<int>(Header.BakeFrameCount));

			pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
			CustomLayerData[Schema::HeaderDictionary] = pxr::VtValue(HeaderData);
			Layer->SetCustomLayerData(CustomLayerData);
			UE::USDCurves::WriteTimeHeader(Layer, MakeTimeMapping(Header.TickResolution, Header.DisplayRate));
		}

		/** Puts the prim names the writer chose into the header's character list. */
		void WriteCharacterNames(const pxr::SdfLayerHandle& Layer, const TArray<FString>& CharacterNames)
		{
			pxr::VtArray<std::string> Names;
			for (const FString& Name : CharacterNames)
			{
				Names.push_back(ToUtf8(Name));
			}
			pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
			pxr::VtDictionary HeaderData = CustomLayerData[Schema::HeaderDictionary].GetWithDefault<pxr::VtDictionary>();
			HeaderData[Schema::HeaderCharacters] = pxr::VtValue(Names);
			CustomLayerData[Schema::HeaderDictionary] = pxr::VtValue(HeaderData);
			Layer->SetCustomLayerData(CustomLayerData);
		}
	}
#endif // USE_USD_SDK

	UE::FUsdStage CreateExportStage()
	{
		return UnrealUSDWrapper::NewStage();
	}

	bool WriteToStage(const FUSDAnimFile& File, const UE::FUsdStage& InStage, FUSDAnimMessages& OutMessages, const FWriteOptions& Options, FStageLayout* OutLayout)
	{
#if USE_USD_SDK
		using namespace WriterPrivate;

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
			OutMessages.Errors.Add(TEXT("There is no USD stage to write to."));
			return false;
		}

		const int32 NumErrorsBefore = OutMessages.Errors.Num();
		const pxr::TfToken RootName(ToUtf8(FLayerWriter::RootPrimName(File)));
		WriteHeader(Stage, File, RootName);
		const FUsdStageInfo StageInfo(Stage);
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		FStageLayout Layout;
		{
			pxr::SdfChangeBlock ChangeBlock;
			FLayerWriter Writer(File, Layer, StageInfo, Options, Layout, OutMessages);
			Writer.Write();
			WriteCharacterNames(Layer, Writer.GetCharacterNames());
		}
		if (OutLayout)
		{
			*OutLayout = MoveTemp(Layout);
		}
		return OutMessages.Errors.Num() == NumErrorsBefore;
#else
		OutMessages.Errors.Add(TEXT("USD isn't available on this platform."));
		return false;
#endif // USE_USD_SDK
	}

	bool WriteBakedSamples(const FUSDAnimFile& File, const UE::FUsdStage& InStage, const FStageLayout& Layout, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		using namespace WriterPrivate;

		FScopedUsdAllocs UsdAllocs;
		const pxr::UsdStageRefPtr Stage{InStage};
		if (!Stage)
		{
			OutMessages.Errors.Add(TEXT("There is no USD stage to write baked controls to."));
			return false;
		}

		const int32 NumErrorsBefore = OutMessages.Errors.Num();
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		TArray<FBakedJob> Jobs;
		for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num() && Layout.Characters.IsValidIndex(CharacterIndex); ++CharacterIndex)
		{
			const TArray<FUSDAnimComponent>& Components = File.Characters[CharacterIndex].Components;
			const TArray<FStageLayout::FComponent>& ComponentLayouts = Layout.Characters[CharacterIndex].Components;
			for (int32 ComponentIndex = 0; ComponentIndex < Components.Num() && ComponentLayouts.IsValidIndex(ComponentIndex); ++ComponentIndex)
			{
				const TArray<FUSDAnimBakedRig>& BakedRigs = Components[ComponentIndex].BakedRigs;
				const TArray<FString>& BakedRigPrims = ComponentLayouts[ComponentIndex].BakedRigPrims;
				const TArray<TArray<FString>>& RigPrims = ComponentLayouts[ComponentIndex].BakedControlPrims;
				for (int32 RigIndex = 0; RigIndex < BakedRigs.Num() && RigPrims.IsValidIndex(RigIndex); ++RigIndex)
				{
					if (BakedRigPrims.IsValidIndex(RigIndex) && !BakedRigPrims[RigIndex].IsEmpty())
					{
						const pxr::SdfPath AttributePath = pxr::SdfPath(ToUtf8(BakedRigPrims[RigIndex])).AppendProperty(pxr::TfToken(Schema::BakedComponentTransform));
						if (const pxr::SdfAttributeSpecHandle Attribute = Layer->GetAttributeAtPath(AttributePath))
						{
							Jobs.Add({ Attribute, nullptr, &BakedRigs[RigIndex].ComponentTransforms });
						}
					}

					const TArray<FUSDAnimBakedControl>& Controls = BakedRigs[RigIndex].Controls;
					for (int32 ControlIndex = 0; ControlIndex < Controls.Num() && RigPrims[RigIndex].IsValidIndex(ControlIndex); ++ControlIndex)
					{
						const FString& PrimPath = RigPrims[RigIndex][ControlIndex];
						if (PrimPath.IsEmpty())
						{
							continue;
						}
						const FUSDAnimBakedControl& Control = Controls[ControlIndex];
						const pxr::SdfPath AttributePath = pxr::SdfPath(ToUtf8(PrimPath)).AppendProperty(BakedAttributeName(Control.ControlType));
						if (const pxr::SdfAttributeSpecHandle Attribute = Layer->GetAttributeAtPath(AttributePath))
						{
							Jobs.Add({ Attribute, &Control });
						}
						else
						{
							OutMessages.Errors.Add(FString::Printf(TEXT("Baked control '%s' has no attribute %s to write its samples to"), *Control.Name, UTF8_TO_TCHAR(AttributePath.GetText())));
						}
					}
				}
			}
		}

		{
			pxr::SdfChangeBlock ChangeBlock;
			SetBakedSamples(Jobs, File.Header, FUsdStageInfo(Stage), OutMessages);
		}
		return OutMessages.Errors.Num() == NumErrorsBefore;
#else
		OutMessages.Errors.Add(TEXT("USD isn't available on this platform."));
		return false;
#endif // USE_USD_SDK
	}

	void WriteBakedTransform(const UE::FUsdStage& InStage, const FString& PrimPath, const FUSDAnimHeader& Header, const TArray<FTransform>& Transforms, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		using namespace WriterPrivate;

		FScopedUsdAllocs UsdAllocs;
		const pxr::UsdStageRefPtr Stage{InStage};
		if (!Stage || Transforms.IsEmpty())
		{
			return;
		}
		const pxr::SdfPrimSpecHandle Prim = Stage->GetRootLayer()->GetPrimAtPath(pxr::SdfPath(ToUtf8(PrimPath)));
		if (!Prim)
		{
			OutMessages.Warnings.Add(FString::Printf(TEXT("There is no prim %s for a baked transform"), *PrimPath));
			return;
		}

		const FUsdStageInfo StageInfo(Stage);
		const pxr::TfToken OpName = pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform);
		pxr::SdfChangeBlock ChangeBlock;
		pxr::VtArray<pxr::TfToken> OpOrder;
		OpOrder.push_back(OpName);
		SetUniform(Prim, pxr::UsdGeomTokens->xformOpOrder.GetString(), pxr::SdfValueTypeNames->TokenArray, pxr::VtValue(OpOrder));
		const pxr::SdfAttributeSpecHandle Attribute = NewAttribute(Prim, OpName.GetString(), pxr::SdfValueTypeNames->Matrix4d, false);
		if (!Attribute)
		{
			OutMessages.Warnings.Add(FString::Printf(TEXT("Couldn't create the transform of prim %s"), *PrimPath));
			return;
		}

		if (IsConstant(Transforms))
		{
			Attribute->SetDefaultValue(pxr::VtValue(UnrealToUsd::ConvertTransform(StageInfo, Transforms[0])));
			return;
		}
		Attribute->SetInfo(pxr::SdfFieldKeys->TimeSamples, pxr::VtValue(TransformSamples(Transforms, Header, StageInfo)));
#endif // USE_USD_SDK
	}

	void WriteBakedCurves(const UE::FUsdStage& InStage, const FString& PrimPath, const FUSDAnimHeader& Header, const TArray<FBakedCurve>& Curves, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		using namespace WriterPrivate;

		FScopedUsdAllocs UsdAllocs;
		const pxr::UsdStageRefPtr Stage{InStage};
		if (!Stage || Curves.IsEmpty())
		{
			return;
		}
		const pxr::SdfPrimSpecHandle Prim = Stage->GetRootLayer()->GetPrimAtPath(pxr::SdfPath(ToUtf8(PrimPath)));
		if (!Prim)
		{
			OutMessages.Warnings.Add(FString::Printf(TEXT("There is no prim %s for baked curves"), *PrimPath));
			return;
		}

		pxr::SdfChangeBlock ChangeBlock;
		FNameScope Names;
		for (const FBakedCurve& Curve : Curves)
		{
			if (Curve.Values.IsEmpty())
			{
				continue;
			}
			const FString CurveName = Curve.Name.ToString();
			const FString Identifier = UsdUtils::SanitizeUsdIdentifier(*CurveName);
			const std::string AttributeName = ToUtf8(Names.ClaimExact(FString(Schema::CurvesPrefix) + (Identifier.IsEmpty() ? FString(TEXT("Curve")) : Identifier)));
			const pxr::SdfAttributeSpecHandle Attribute = NewAttribute(Prim, AttributeName, pxr::SdfValueTypeNames->Float, false, true);
			if (!Attribute)
			{
				OutMessages.Warnings.Add(FString::Printf(TEXT("Couldn't create the attribute of curve '%s' on %s"), *CurveName, *PrimPath));
				continue;
			}

			pxr::VtDictionary CustomData;
			CustomData.SetValueAtPath(Schema::BakedCurveName, pxr::VtValue(ToUtf8(CurveName)));
			Attribute->SetInfo(pxr::SdfFieldKeys->CustomData, pxr::VtValue(CustomData));

			const float First = Curve.Values[0];
			if (Algo::AllOf(Curve.Values, [First](float Value) { return Value == First; }))
			{
				Attribute->SetDefaultValue(pxr::VtValue(First));
				continue;
			}
			pxr::SdfTimeSampleMap Samples;
			for (int32 Index = 0; Index < Curve.Values.Num(); ++Index)
			{
				Samples[BakeTimeCode(Header, Index)] = pxr::VtValue(Curve.Values[Index]);
			}
			Attribute->SetInfo(pxr::SdfFieldKeys->TimeSamples, pxr::VtValue(Samples));
		}
#endif // USE_USD_SDK
	}

	FString DefineSkelRoot(const UE::FUsdStage& InStage, const FString& ParentPrimPath, const FString& Name)
	{
#if USE_USD_SDK
		using namespace WriterPrivate;

		FScopedUsdAllocs UsdAllocs;
		const pxr::UsdStageRefPtr Stage{InStage};
		if (!Stage)
		{
			return FString();
		}

		const pxr::SdfPath ParentPath(ToUtf8(ParentPrimPath));
		const FString Sanitized = UsdUtils::SanitizeUsdIdentifier(*Name);
		const FString Base = Sanitized.IsEmpty() ? FString(TEXT("SkeletalMesh")) : Sanitized;
		FString ChildName = Base;
		for (int32 Suffix = 1; Stage->GetPrimAtPath(ParentPath.AppendChild(pxr::TfToken(ToUtf8(ChildName)))); ++Suffix)
		{
			ChildName = FString::Printf(TEXT("%s_%d"), *Base, Suffix);
		}

		const pxr::UsdPrim Prim = Stage->DefinePrim(ParentPath.AppendChild(pxr::TfToken(ToUtf8(ChildName))), pxr::TfToken("SkelRoot"));
		return Prim ? FString(UTF8_TO_TCHAR(Prim.GetPath().GetText())) : FString();
#else
		return FString();
#endif // USE_USD_SDK
	}

	bool DefineSkeleton(const UE::FUsdStage& InStage, const FString& HostPrimPath, const FReferenceSkeleton* RefSkeleton, UE::FUsdPrim& OutSkeleton, UE::FUsdPrim& OutAnimation, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		using namespace WriterPrivate;

		FScopedUsdAllocs UsdAllocs;
		const pxr::UsdStageRefPtr Stage{InStage};
		if (!Stage)
		{
			return false;
		}

		const pxr::SdfPath HostPath(ToUtf8(HostPrimPath));
		pxr::UsdPrim AnimationPrim = Stage->DefinePrim(HostPath.AppendChild(pxr::TfToken(Schema::SkelAnimationPrim)), pxr::TfToken("SkelAnimation"));
		if (!AnimationPrim)
		{
			OutMessages.Warnings.Add(FString::Printf(TEXT("Couldn't create the SkelAnimation prim under %s"), *HostPrimPath));
			return false;
		}
		OutAnimation = UE::FUsdPrim(AnimationPrim);
		if (!RefSkeleton)
		{
			return true;
		}

		pxr::UsdPrim SkeletonPrim = Stage->DefinePrim(HostPath.AppendChild(pxr::TfToken(Schema::SkeletonPrim)), pxr::TfToken("Skeleton"));
		pxr::UsdSkelSkeleton Skeleton(SkeletonPrim);
		if (!Skeleton || !UnrealToUsd::ConvertSkeleton(*RefSkeleton, Skeleton))
		{
			OutMessages.Warnings.Add(FString::Printf(TEXT("Couldn't create the Skeleton prim under %s"), *HostPrimPath));
			return false;
		}
		UsdUtils::BindAnimationSource(SkeletonPrim, AnimationPrim);
		OutSkeleton = UE::FUsdPrim(SkeletonPrim);
		return true;
#else
		return false;
#endif // USE_USD_SDK
	}

	bool SaveStage(const UE::FUsdStage& InStage, const FString& FilePath, FUSDAnimMessages& OutMessages)
	{
		if (!InStage)
		{
			OutMessages.Errors.Add(TEXT("There is no USD stage to save."));
			return false;
		}

		const FString Extension = FPaths::GetExtension(FilePath).ToLower();
		if (Extension != TEXT("usda") && Extension != TEXT("usdc") && Extension != TEXT("usd"))
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("'%s' must end in .usda, .usdc or .usd"), *FilePath));
			return false;
		}

		const FString FullPath = FPaths::ConvertRelativePathToFull(FilePath);
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(FullPath), true);
		if (!InStage.GetRootLayer().Export(*FullPath))
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("Couldn't save '%s'"), *FullPath));
			return false;
		}
		return true;
	}

	bool WriteFile(const FUSDAnimFile& File, const FString& FilePath, FUSDAnimMessages& OutMessages)
	{
		const UE::FUsdStage Stage = CreateExportStage();
		return WriteToStage(File, Stage, OutMessages) && SaveStage(Stage, FilePath, OutMessages);
	}
}
