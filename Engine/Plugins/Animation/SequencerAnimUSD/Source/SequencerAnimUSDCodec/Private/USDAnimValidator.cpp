// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimValidator.h"

#include "Algo/Find.h"
#include "Async/ParallelFor.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Misc/CString.h"
#include "Misc/Guid.h"
#include "Rigs/RigHierarchyDefines.h"
#include "Templates/Function.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"
#include "USDAnimReader.h"
#include "USDAnimRigUtils.h"
#include "USDAnimSchema.h"
#include "USDAnimTypes.h"
#include "USDCurvesConversion.h"
#include "USDCurvesKeys.h"
#include "USDMemory.h"

#if USE_USD_SDK
#include "USDTypesConversion.h"

#include "USDIncludesStart.h"
#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/vec2f.h"
#include "pxr/base/gf/vec2i.h"
#include "pxr/base/tf/token.h"
#include "pxr/base/tf/type.h"
#include "pxr/base/ts/knot.h"
#include "pxr/base/ts/knotMap.h"
#include "pxr/base/ts/spline.h"
#include "pxr/base/vt/array.h"
#include "pxr/base/vt/dictionary.h"
#include "pxr/base/vt/types.h"
#include "pxr/base/vt/value.h"
#include "pxr/usd/sdf/layer.h"
#include "pxr/usd/sdf/path.h"
#include "pxr/usd/sdf/schema.h"
#include "pxr/usd/sdf/types.h"
#include "pxr/usd/usd/attribute.h"
#include "pxr/usd/usd/prim.h"
#include "pxr/usd/usd/primDefinition.h"
#include "pxr/usd/usd/primRange.h"
#include "pxr/usd/usd/property.h"
#include "pxr/usd/usd/relationship.h"
#include "pxr/usd/usd/resolveInfo.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usd/timeCode.h"
#include "pxr/usd/usdGeom/tokens.h"
#include "pxr/usd/usdGeom/xformOp.h"
#include "USDIncludesEnd.h"

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>
#endif // USE_USD_SDK

namespace UE::SequencerAnimUSD
{
#if USE_USD_SDK
	namespace ValidatorPrivate
	{
		/** Prefix of the SequencerAnimUSD properties and schemas. */
		inline constexpr const char* PropertyNamespace = "sequencerAnim:";
		inline constexpr const char* SchemaPrefix = "SequencerAnim";

		/** Element types a space can be: the rig's transform elements. */
		const TCHAR* const SpaceElementTypes[] = { TEXT("Bone"), TEXT("Null"), TEXT("Control"), TEXT("Reference"), TEXT("Socket") };

		/** A Transform section's channels, as Sequencer names them. */
		const TCHAR* const TransformSectionChannels[] = { TEXT("Location.X"), TEXT("Location.Y"), TEXT("Location.Z"), TEXT("Rotation.X"), TEXT("Rotation.Y"),
			TEXT("Rotation.Z"), TEXT("Scale.X"), TEXT("Scale.Y"), TEXT("Scale.Z") };

		FString ToString(const std::string& String)
		{
			return UsdToUnreal::ConvertString(String);
		}

		FString PathOf(const pxr::UsdObject& Object)
		{
			return ToString(Object.GetPath().GetString());
		}

		bool StartsWith(const std::string& String, const char* Prefix)
		{
			return String.rfind(Prefix, 0) == 0;
		}

		/** The USD name of a value type, or its C++ name when USD has none. */
		FString TypeName(const pxr::TfType& Type)
		{
			const pxr::SdfValueTypeName Name = pxr::SdfSchema::GetInstance().FindType(Type);
			return Name != pxr::SdfValueTypeName() ? ToString(Name.GetAsToken().GetString()) : ToString(Type.GetTypeName());
		}

		FString TypeName(const pxr::SdfValueTypeName& Type)
		{
			return ToString(Type.GetAsToken().GetString());
		}

		/** Sequencer's names for a control type's channels, after the control's name; an empty suffix is the control's only channel. */
		TArray<FString> GetChannelSuffixes(ERigControlType ControlType)
		{
			TArray<FString> Suffixes;
			const auto AddAxes = [&Suffixes](const TCHAR* Group, std::initializer_list<const TCHAR*> Axes)
			{
				for (const TCHAR* Axis : Axes)
				{
					Suffixes.Add(FString::Printf(TEXT(".%s.%s"), Group, Axis));
				}
			};
			switch (ControlType)
			{
			case ERigControlType::Bool:
			case ERigControlType::Float:
			case ERigControlType::ScaleFloat:
			case ERigControlType::Integer:
				Suffixes.Add(FString());
				break;
			case ERigControlType::Vector2D:
				Suffixes.Add(TEXT(".X"));
				Suffixes.Add(TEXT(".Y"));
				break;
			case ERigControlType::Position:
				AddAxes(TEXT("Location"), { TEXT("X"), TEXT("Y"), TEXT("Z") });
				break;
			case ERigControlType::Rotator:
				AddAxes(TEXT("Rotation"), { TEXT("Roll"), TEXT("Pitch"), TEXT("Yaw") });
				break;
			case ERigControlType::Scale:
				AddAxes(TEXT("Scale"), { TEXT("X"), TEXT("Y"), TEXT("Z") });
				break;
			case ERigControlType::TransformNoScale:
				AddAxes(TEXT("Location"), { TEXT("X"), TEXT("Y"), TEXT("Z") });
				AddAxes(TEXT("Rotation"), { TEXT("X"), TEXT("Y"), TEXT("Z") });
				break;
			case ERigControlType::Transform:
			case ERigControlType::EulerTransform:
				AddAxes(TEXT("Location"), { TEXT("X"), TEXT("Y"), TEXT("Z") });
				AddAxes(TEXT("Rotation"), { TEXT("X"), TEXT("Y"), TEXT("Z") });
				AddAxes(TEXT("Scale"), { TEXT("X"), TEXT("Y"), TEXT("Z") });
				break;
			default:
				break;
			}
			return Suffixes;
		}

		/** A channel attribute checked with USDCurves after the walk, in parallel. */
		struct FCurveJob
		{
			pxr::UsdAttribute Attribute;
			TArray<FString> Errors;
			TArray<FString> Warnings;
		};

		/** What a target relationship can point at in the file. */
		enum class ETargetPrimKind : uint8
		{
			Character,
			Component,
			ControlRigTrack,
			Track
		};

		struct FTargetPrim
		{
			ETargetPrimKind Kind = ETargetPrimKind::Character;
			/** The binding of the character the prim belongs to. */
			FString CharacterBindingGuid;
		};

		/** A Control Rig track's control list, for its baked controls. */
		struct FRigTrack
		{
			int32 ControlCount = INDEX_NONE;
			FString ControlsHash;
		};

		/** Where a track is in the file. */
		struct FTrackContext
		{
			pxr::UsdPrim Character;
			/** The component's public prim: the character prim for the actor root; invalid when the component has none. */
			pxr::UsdPrim Public;
			pxr::UsdPrim Track;
			EUSDAnimTrackKind Kind = EUSDAnimTrackKind::ControlRig;
		};

		/** Walks one stage the way the reader does and checks what it finds. Every method runs inside the caller's FScopedUsdAllocs. */
		class FStageValidator
		{
		public:
			FStageValidator(const pxr::UsdStageRefPtr& InStage, FUSDAnimMessages& InMessages)
				: Stage(InStage)
				, Messages(InMessages)
			{
			}

			void Validate()
			{
				if (!ValidateHeader())
				{
					return;
				}
				ValidateStageMetadata();

				const pxr::UsdPrim Root = Stage->GetDefaultPrim();
				if (!HasApi(Root, Schema::SequenceAPI))
				{
					Error(TEXT("The file's default prim isn't a SequencerAnimUSD root prim (SequencerAnimSequenceAPI)."));
					return;
				}
				Visit(Root);

				const TArray<pxr::UsdPrim> Characters = FindCharacters(Root);
				IndexTargets(Characters);
				ValidateSequenceData(Root);
				for (const pxr::UsdPrim& Character : Characters)
				{
					ValidateCharacter(Character);
				}
				ValidateCurves();
				ValidateUnvisited();
			}

		private:
			void Error(const FString& Message)
			{
				Messages.Errors.Add(Message);
			}

			void Warning(const FString& Message)
			{
				Messages.Warnings.Add(Message);
			}

			static bool HasApi(const pxr::UsdPrim& Prim, const char* SchemaName)
			{
				return Prim && Prim.HasAPI(pxr::TfToken(SchemaName));
			}

			static bool HasTargetApi(const pxr::UsdPrim& Prim, const char* Instance)
			{
				return Prim && Prim.HasAPI(pxr::TfToken(Schema::TargetAPI), pxr::TfToken(Instance));
			}

			static bool HasAnySequencerAnimApi(const pxr::UsdPrim& Prim)
			{
				for (const pxr::TfToken& Applied : Prim.GetAppliedSchemas())
				{
					if (StartsWith(Applied.GetString(), SchemaPrefix))
					{
						return true;
					}
				}
				return false;
			}

			/** The attribute's value at Time, whatever its type; empty when it has none. */
			static pxr::VtValue GetValue(const pxr::UsdAttribute& Attribute, pxr::UsdTimeCode Time = pxr::UsdTimeCode::Default())
			{
				pxr::VtValue Value;
				if (Attribute)
				{
					Attribute.Get(&Value, Time);
				}
				return Value;
			}

			/** A prim attribute's default or fallback value, when it holds ValueType. */
			template<typename ValueType>
			static bool GetDefault(const pxr::UsdPrim& Prim, const std::string& Name, ValueType& OutValue)
			{
				const pxr::VtValue Value = GetValue(Prim.GetAttribute(pxr::TfToken(Name)));
				if (!Value.IsHolding<ValueType>())
				{
					return false;
				}
				OutValue = Value.UncheckedGet<ValueType>();
				return true;
			}

			/** As GetDefault, for an authored value only. */
			template<typename ValueType>
			static bool GetAuthored(const pxr::UsdPrim& Prim, const std::string& Name, ValueType& OutValue)
			{
				const pxr::UsdAttribute Attribute = Prim.GetAttribute(pxr::TfToken(Name));
				return Attribute && Attribute.HasAuthoredValue() && GetDefault(Prim, Name, OutValue);
			}

			static FString GetString(const pxr::UsdPrim& Prim, const std::string& Name)
			{
				std::string Value;
				return GetDefault(Prim, Name, Value) ? ToString(Value) : FString();
			}

			static FString GetToken(const pxr::UsdPrim& Prim, const std::string& Name)
			{
				pxr::TfToken Value;
				return GetDefault(Prim, Name, Value) ? ToString(Value.GetString()) : FString();
			}

			template<typename EnumType>
			static EnumType GetEnum(const pxr::UsdPrim& Prim, const std::string& Name, EnumType Default)
			{
				const int64 Value = StaticEnum<EnumType>()->GetValueByNameString(GetToken(Prim, Name));
				return Value == INDEX_NONE ? Default : static_cast<EnumType>(Value);
			}

			template<typename EnumType>
			static FString EnumName(EnumType Value)
			{
				return StaticEnum<EnumType>()->GetNameStringByValue(static_cast<int64>(Value));
			}

			static bool HasAuthoredDefault(const pxr::UsdAttribute& Attribute)
			{
				return Attribute && Attribute.GetResolveInfo(pxr::UsdTimeCode::Default()).GetSource() == pxr::UsdResolveInfoSourceDefault;
			}

			/** The type of the attribute's value: its spline's, else its first sample's, else its default's; unknown when it has none. */
			static pxr::TfType GetValueType(const pxr::UsdAttribute& Attribute)
			{
				if (Attribute.HasSpline())
				{
					return Attribute.GetSpline().GetValueType();
				}
				std::vector<double> Times;
				Attribute.GetTimeSamples(&Times);
				const pxr::VtValue Value = GetValue(Attribute, Times.empty() ? pxr::UsdTimeCode::Default() : pxr::UsdTimeCode(Times[0]));
				return Value.IsEmpty() ? pxr::TfType() : Value.GetType();
			}

			static pxr::TfToken TransformOpName()
			{
				return pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform);
			}

			/** The Sequencer channel name of a channel attribute: its custom data name, else its base name. */
			static FString GetChannelName(const pxr::UsdAttribute& Attribute)
			{
				const pxr::VtValue Name = Attribute.GetCustomDataByKey(pxr::TfToken(UE::USDCurves::Keys::Name));
				return Name.IsHolding<std::string>() ? ToString(Name.UncheckedGet<std::string>()) : ToString(Attribute.GetBaseName().GetString());
			}

			/** The channel attributes of a prim, in property order. */
			static std::vector<pxr::UsdAttribute> GetChannelAttributes(const pxr::UsdPrim& Prim)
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

			/**
			 * Marks a prim as read and checks its authored sequencerAnim attributes: the value type against the schema's, and tokens
			 * against the allowed ones. Attributes starting with DynamicPrefix aren't in the schemas.
			 */
			void Visit(const pxr::UsdPrim& Prim, const char* DynamicPrefix = nullptr)
			{
				Visited.insert(Prim.GetPath());
				const pxr::UsdPrimDefinition& Definition = Prim.GetPrimDefinition();
				for (const pxr::UsdAttribute& Attribute : Prim.GetAuthoredAttributes())
				{
					const std::string& Name = Attribute.GetName().GetString();
					if (!StartsWith(Name, PropertyNamespace))
					{
						continue;
					}
					const pxr::UsdPrimDefinition::Attribute AttributeDefinition = Definition.GetAttributeDefinition(Attribute.GetName());
					if (!AttributeDefinition)
					{
						if (!DynamicPrefix || !StartsWith(Name, DynamicPrefix))
						{
							Warning(FString::Printf(TEXT("%s isn't declared by the SequencerAnimUSD schemas of its prim, so an import ignores it"), *PathOf(Attribute)));
						}
						continue;
					}

					const pxr::TfType ExpectedType = AttributeDefinition.GetTypeName().GetType();
					const pxr::TfType ValueType = GetValueType(Attribute);
					if (!ValueType.IsUnknown() && ValueType != ExpectedType)
					{
						Error(FString::Printf(TEXT("%s holds a %s value, but the schema declares %s, so an import can't read it"),
							*PathOf(Attribute), *TypeName(ValueType), *TypeName(AttributeDefinition.GetTypeName())));
						continue;
					}

					pxr::VtTokenArray AllowedTokens;
					if (!AttributeDefinition.GetMetadata(pxr::SdfFieldKeys->AllowedTokens, &AllowedTokens) || AllowedTokens.empty())
					{
						continue;
					}
					const pxr::VtValue Value = GetValue(Attribute);
					pxr::VtTokenArray Tokens;
					if (Value.IsHolding<pxr::TfToken>())
					{
						Tokens.push_back(Value.UncheckedGet<pxr::TfToken>());
					}
					else if (Value.IsHolding<pxr::VtTokenArray>())
					{
						Tokens = Value.UncheckedGet<pxr::VtTokenArray>();
					}
					for (const pxr::TfToken& Token : Tokens)
					{
						if (std::find(AllowedTokens.cbegin(), AllowedTokens.cend(), Token) == AllowedTokens.cend())
						{
							Warning(FString::Printf(TEXT("%s has the value '%s', which isn't one of its allowed tokens"), *PathOf(Attribute), UTF8_TO_TCHAR(Token.GetText())));
						}
					}
				}
			}

			/** Children of a container prim without the API its children have; those with another SequencerAnimUSD API are reported as unread instead. */
			void ValidateChildren(const pxr::UsdPrim& Parent, const char* SchemaName, const TCHAR* What)
			{
				for (const pxr::UsdPrim& Child : Parent.GetChildren())
				{
					if (!HasApi(Child, SchemaName) && !HasAnySequencerAnimApi(Child))
					{
						Warning(FString::Printf(TEXT("%s isn't a %s (%s), so an import ignores it"), *PathOf(Child), What, UTF8_TO_TCHAR(SchemaName)));
					}
				}
			}

			template<typename ValueType>
			static ValueType GetEntry(const pxr::VtDictionary& Data, const char* Key, const ValueType& Default)
			{
				const pxr::VtDictionary::const_iterator Entry = Data.find(Key);
				return Entry != Data.end() && Entry->second.IsHolding<ValueType>() ? Entry->second.UncheckedGet<ValueType>() : Default;
			}

			/** The header's keys and their types; stops the walk when there is no header or a reader can't read its version. */
			bool ValidateHeader()
			{
				const pxr::VtDictionary CustomLayerData = Stage->GetRootLayer()->GetCustomLayerData();
				const pxr::VtValue* HeaderValue = CustomLayerData.GetValueAtPath(Schema::HeaderDictionary);
				if (!HeaderValue || !HeaderValue->IsHolding<pxr::VtDictionary>())
				{
					Error(TEXT("The file has no SequencerAnimUSD header (customLayerData.sequencerAnim)."));
					return false;
				}
				const pxr::VtDictionary& Data = HeaderValue->UncheckedGet<pxr::VtDictionary>();

				struct FHeaderKey
				{
					const char* Name;
					pxr::TfType Type;
					bool bRequired;
				};
				const pxr::TfType StringType = pxr::TfType::Find<std::string>();
				const pxr::TfType IntType = pxr::TfType::Find<int>();
				const pxr::TfType PairType = pxr::TfType::Find<pxr::GfVec2i>();
				const FHeaderKey Keys[] = {
					{ Schema::HeaderFormatVersion, StringType, true },
					{ Schema::HeaderEngineVersion, StringType, false },
					{ Schema::HeaderEngineChangelist, IntType, false },
					{ Schema::HeaderTool, StringType, false },
					{ Schema::HeaderDateCreated, StringType, false },
					{ Schema::HeaderDateModified, StringType, false },
					{ Schema::HeaderUser, StringType, false },
					{ Schema::HeaderMachine, StringType, false },
					{ Schema::HeaderSequencePath, StringType, false },
					{ Schema::HeaderSequenceGuid, StringType, false },
					{ Schema::HeaderCharacters, pxr::TfType::Find<pxr::VtArray<std::string>>(), true },
					{ Schema::HeaderDisplayRate, PairType, true },
					{ Schema::HeaderTickResolution, PairType, true },
					{ Schema::HeaderPlaybackRange, PairType, false },
					{ Schema::HeaderExportRange, PairType, true },
					{ Schema::HeaderBakeStartFrame, IntType, false },
					{ Schema::HeaderBakeFrameStep, IntType, false },
					{ Schema::HeaderBakeFrameCount, IntType, false } };
				for (const FHeaderKey& Key : Keys)
				{
					const pxr::VtDictionary::const_iterator Entry = Data.find(Key.Name);
					if (Entry == Data.end())
					{
						if (Key.bRequired)
						{
							Error(FString::Printf(TEXT("The header has no %s."), UTF8_TO_TCHAR(Key.Name)));
						}
						continue;
					}
					if (Entry->second.GetType() != Key.Type)
					{
						const FString Message = FString::Printf(TEXT("The header's %s is a %s, not a %s."), UTF8_TO_TCHAR(Key.Name), *TypeName(Entry->second.GetType()), *TypeName(Key.Type));
						if (Key.bRequired)
						{
							Error(Message);
						}
						else
						{
							Warning(Message);
						}
					}
				}

				const FString FormatVersion = ToString(GetEntry<std::string>(Data, Schema::HeaderFormatVersion, std::string()));
				if (FormatVersion.IsEmpty())
				{
					// A missing or mistyped version is reported above
					const pxr::VtDictionary::const_iterator Version = Data.find(Schema::HeaderFormatVersion);
					if (Version != Data.end() && Version->second.IsHolding<std::string>())
					{
						Error(FString::Printf(TEXT("The header's %s is empty."), UTF8_TO_TCHAR(Schema::HeaderFormatVersion)));
					}
					return false;
				}
				if (FCString::Atoi(*FormatVersion) > FormatVersionMajor)
				{
					Error(FString::Printf(TEXT("The file's format version '%s' is newer than this reader (%d.%d)."), *FormatVersion, FormatVersionMajor, FormatVersionMinor));
					return false;
				}

				const pxr::GfVec2i DisplayRate = GetEntry<pxr::GfVec2i>(Data, Schema::HeaderDisplayRate, pxr::GfVec2i(30, 1));
				const pxr::GfVec2i TickResolution = GetEntry<pxr::GfVec2i>(Data, Schema::HeaderTickResolution, pxr::GfVec2i(24000, 1));
				Header.DisplayRate = FFrameRate(30, 1);
				Header.TickResolution = FFrameRate(24000, 1);
				if (DisplayRate[0] <= 0 || DisplayRate[1] <= 0 || TickResolution[0] <= 0 || TickResolution[1] <= 0)
				{
					Error(TEXT("The file's header has an invalid display rate or tick resolution."));
				}
				else
				{
					Header.DisplayRate = FFrameRate(DisplayRate[0], DisplayRate[1]);
					Header.TickResolution = FFrameRate(TickResolution[0], TickResolution[1]);
				}
				const pxr::GfVec2i ExportRange = GetEntry<pxr::GfVec2i>(Data, Schema::HeaderExportRange, pxr::GfVec2i(0, 0));
				Header.ExportStart = ExportRange[0];
				Header.ExportEnd = ExportRange[1];
				if (Header.ExportEnd < Header.ExportStart)
				{
					Warning(FString::Printf(TEXT("The header's export range [%d, %d] ends before it starts."), Header.ExportStart, Header.ExportEnd));
				}
				Header.BakeStartFrame = GetEntry<int>(Data, Schema::HeaderBakeStartFrame, 0);
				Header.BakeFrameStep = GetEntry<int>(Data, Schema::HeaderBakeFrameStep, 1);
				Header.BakeFrameCount = GetEntry<int>(Data, Schema::HeaderBakeFrameCount, 0);
				if (Header.BakeFrameStep < 1)
				{
					Warning(FString::Printf(TEXT("The header's bakeFrameStep is %d; baked frames are at least one frame apart."), Header.BakeFrameStep));
					Header.BakeFrameStep = 1;
				}
				if (Header.BakeFrameCount < 0)
				{
					Warning(FString::Printf(TEXT("The header's bakeFrameCount is %d."), Header.BakeFrameCount));
					Header.BakeFrameCount = 0;
				}

				const pxr::VtDictionary::const_iterator Characters = Data.find(Schema::HeaderCharacters);
				// The reader reads every character prim when the list is empty
				bHasCharacterList = Characters != Data.end() && Characters->second.IsHolding<pxr::VtArray<std::string>>()
					&& !Characters->second.UncheckedGet<pxr::VtArray<std::string>>().empty();
				if (bHasCharacterList)
				{
					for (const std::string& Name : Characters->second.UncheckedGet<pxr::VtArray<std::string>>())
					{
						Header.CharacterNames.Add(ToString(Name));
					}
				}
				return true;
			}

			/** The layer metadata that other tools read, against the header. */
			void ValidateStageMetadata()
			{
				const double TicksPerSecond = Header.TickResolution.AsDecimal();
				if (!FMath::IsNearlyEqual(Stage->GetTimeCodesPerSecond(), TicksPerSecond, TicksPerSecond * 1e-9))
				{
					Warning(FString::Printf(TEXT("The stage's timeCodesPerSecond is %g, not the header's tick resolution (%g), so other tools play the file at the wrong speed."),
						Stage->GetTimeCodesPerSecond(), TicksPerSecond));
				}
				const double FramesPerSecond = Header.DisplayRate.AsDecimal();
				if (!FMath::IsNearlyEqual(Stage->GetFramesPerSecond(), FramesPerSecond, FramesPerSecond * 1e-9))
				{
					Warning(FString::Printf(TEXT("The stage's framesPerSecond is %g, not the header's display rate (%g)."), Stage->GetFramesPerSecond(), FramesPerSecond));
				}
				UE::USDCurves::FTimeMapping TimeHeader;
				FString TimeHeaderError;
				if (!UE::USDCurves::ReadTimeHeader(Stage->GetRootLayer(), TimeHeader, TimeHeaderError))
				{
					Warning(FString::Printf(TEXT("The layer has no readable USDCurves time header: %s."), *TimeHeaderError));
				}
				else if (TimeHeader.TickResolution != Header.TickResolution || TimeHeader.DisplayRate != Header.DisplayRate)
				{
					Warning(TEXT("The layer's USDCurves time header doesn't have the header's tick resolution and display rate."));
				}
				else if (TimeHeader.TimeCodeAtSecondZero != 0.0)
				{
					Warning(FString::Printf(TEXT("The layer's USDCurves time header has timeCodeAtSecondZero %g, but this format's second 0 is time code 0."), TimeHeader.TimeCodeAtSecondZero));
				}
				const FUsdStageInfo StageInfo(Stage);
				if (StageInfo.UpAxis != EUsdUpAxis::ZAxis)
				{
					Warning(TEXT("The stage's upAxis isn't Z."));
				}
				if (!FMath::IsNearlyEqual(StageInfo.MetersPerUnit, 0.01, 1e-9))
				{
					Warning(FString::Printf(TEXT("The stage's metersPerUnit is %g, not 0.01."), StageInfo.MetersPerUnit));
				}
				if (Stage->HasAuthoredTimeCodeRange()
					&& (Stage->GetStartTimeCode() != static_cast<double>(Header.ExportStart) || Stage->GetEndTimeCode() != static_cast<double>(Header.ExportEnd)))
				{
					Warning(FString::Printf(TEXT("The stage's time code range [%g, %g] isn't the header's export range [%d, %d]."),
						Stage->GetStartTimeCode(), Stage->GetEndTimeCode(), Header.ExportStart, Header.ExportEnd));
				}
			}

			/** The character prims the header lists, or every one when it has no list. */
			TArray<pxr::UsdPrim> FindCharacters(const pxr::UsdPrim& Root)
			{
				TArray<pxr::UsdPrim> Characters;
				TSet<FString> Listed;
				for (const FString& Name : Header.CharacterNames)
				{
					if (Listed.Contains(Name))
					{
						Warning(FString::Printf(TEXT("The header lists character '%s' more than once."), *Name));
						continue;
					}
					Listed.Add(Name);
					const pxr::UsdPrim Prim = Root.GetChild(UnrealToUsd::ConvertToken(*Name).Get());
					if (HasApi(Prim, Schema::CharacterAPI))
					{
						Characters.Add(Prim);
					}
					else
					{
						Error(FString::Printf(TEXT("The header lists character '%s', but there is no such character prim."), *Name));
					}
				}
				for (const pxr::UsdPrim& Child : Root.GetChildren())
				{
					if (!HasApi(Child, Schema::CharacterAPI) || Listed.Contains(ToString(Child.GetName().GetString())))
					{
						continue;
					}
					if (bHasCharacterList)
					{
						Warning(FString::Printf(TEXT("%s is a character the header doesn't list, so an import ignores it"), *PathOf(Child)));
					}
					else
					{
						Characters.Add(Child);
					}
				}
				return Characters;
			}

			static pxr::UsdPrim GetPublicPrim(const pxr::UsdPrim& Character, const pxr::UsdPrim& Scope)
			{
				return Scope.GetName() == Character.GetName() ? Character : Character.GetChild(Scope.GetName());
			}

			/** The prims a target relationship can point at: characters, components and tracks. */
			void IndexTargets(const TArray<pxr::UsdPrim>& Characters)
			{
				for (const pxr::UsdPrim& Character : Characters)
				{
					const FString BindingGuid = GetString(Character, Schema::BindingGuid);
					TargetPrims.Add(PathOf(Character), FTargetPrim{ ETargetPrimKind::Character, BindingGuid });
					const pxr::UsdPrim SequencerScope = Character.GetChild(pxr::TfToken(Schema::SequencerPrim));
					if (!SequencerScope)
					{
						continue;
					}
					for (const pxr::UsdPrim& Scope : SequencerScope.GetChildren())
					{
						const pxr::UsdPrim Public = GetPublicPrim(Character, Scope);
						if (Public && Public != Character)
						{
							TargetPrims.Add(PathOf(Public), FTargetPrim{ ETargetPrimKind::Component, BindingGuid });
						}
						for (const pxr::UsdPrim& Track : Scope.GetChildren())
						{
							if (HasApi(Track, Schema::TrackAPI))
							{
								const bool bRig = GetEnum(Track, Schema::Kind, EUSDAnimTrackKind::ControlRig) == EUSDAnimTrackKind::ControlRig;
								TargetPrims.Add(PathOf(Track), FTargetPrim{ bRig ? ETargetPrimKind::ControlRigTrack : ETargetPrimKind::Track, BindingGuid });
							}
						}
					}
				}
			}

			/** The anim layers and global time warp under <Root>/Sequencer. */
			void ValidateSequenceData(const pxr::UsdPrim& Root)
			{
				const pxr::UsdPrim SequencerScope = Root.GetChild(pxr::TfToken(Schema::SequencerPrim));
				if (!SequencerScope)
				{
					return;
				}
				if (const pxr::UsdPrim LayersScope = SequencerScope.GetChild(pxr::TfToken(Schema::AnimLayersPrim)))
				{
					ValidateChildren(LayersScope, Schema::LayerAPI, TEXT("anim layer"));
					TMap<int32, FString> LayersByIndex;
					for (const pxr::UsdPrim& Layer : LayersScope.GetChildren())
					{
						if (!HasApi(Layer, Schema::LayerAPI))
						{
							continue;
						}
						Visit(Layer);
						LayerPaths.Add(PathOf(Layer));
						int Index = 0;
						if (!GetDefault(Layer, Schema::LayerIndex, Index))
						{
							continue;
						}
						if (const FString* Other = LayersByIndex.Find(Index))
						{
							Warning(FString::Printf(TEXT("Anim layers %s and %s have the same index %d"), **Other, *PathOf(Layer), Index));
						}
						else
						{
							LayersByIndex.Add(Index, PathOf(Layer));
						}
					}
				}
				const pxr::UsdPrim TimeWarp = SequencerScope.GetChild(pxr::TfToken(Schema::TimeWarpPrim));
				if (HasApi(TimeWarp, Schema::TimeWarpAPI))
				{
					ValidateTimeWarp(TimeWarp);
				}
				else if (TimeWarp && !HasAnySequencerAnimApi(TimeWarp))
				{
					Warning(FString::Printf(TEXT("%s isn't a time warp (%s), so an import ignores it"), *PathOf(TimeWarp), UTF8_TO_TCHAR(Schema::TimeWarpAPI)));
				}
			}

			void ValidateCharacter(const pxr::UsdPrim& Character)
			{
				Visit(Character);
				ValidateBakedTransforms(Character.GetAttribute(TransformOpName()));
				const pxr::UsdPrim SequencerScope = Character.GetChild(pxr::TfToken(Schema::SequencerPrim));
				if (!SequencerScope)
				{
					return;
				}
				for (const pxr::UsdPrim& Scope : SequencerScope.GetChildren())
				{
					const pxr::UsdPrim Public = GetPublicPrim(Character, Scope);
					if (!HasApi(Public, Schema::ComponentAPI))
					{
						Warning(FString::Printf(TEXT("Component scope %s has no component prim with SequencerAnimComponentAPI"), *PathOf(Scope)));
					}
					else if (Public != Character)
					{
						Visit(Public);
						ValidateBakedTransforms(Public.GetAttribute(TransformOpName()));
					}
					ValidateComponent(Character, Public, Scope);
				}
			}

			void ValidateComponent(const pxr::UsdPrim& Character, const pxr::UsdPrim& Public, const pxr::UsdPrim& Scope)
			{
				ValidateChildren(Scope, Schema::TrackAPI, TEXT("track"));
				TMap<FString, FRigTrack> RigTracks;
				for (const pxr::UsdPrim& Track : Scope.GetChildren())
				{
					if (!HasApi(Track, Schema::TrackAPI))
					{
						continue;
					}
					FTrackContext Context;
					Context.Character = Character;
					Context.Public = Public;
					Context.Track = Track;
					Context.Kind = GetEnum(Track, Schema::Kind, EUSDAnimTrackKind::ControlRig);
					ValidateTrack(Context);
					if (Context.Kind == EUSDAnimTrackKind::ControlRig)
					{
						FRigTrack& RigTrack = RigTracks.Add(PathOf(Track));
						int ControlCount = 0;
						if (GetAuthored(Track, Schema::RigControlCount, ControlCount))
						{
							RigTrack.ControlCount = ControlCount;
						}
						RigTrack.ControlsHash = GetString(Track, Schema::RigControlsHash);
					}
				}
				if (!Public)
				{
					return;
				}
				for (const pxr::UsdPrim& Child : Public.GetChildren())
				{
					if (HasApi(Child, Schema::BakedControlsAPI))
					{
						ValidateBakedRig(Child, RigTracks);
					}
				}
			}

			void ValidateTrack(const FTrackContext& Context)
			{
				const pxr::UsdPrim& Track = Context.Track;
				Visit(Track);
				if (Context.Kind == EUSDAnimTrackKind::ControlRig && GetString(Track, Schema::RigAsset).IsEmpty() && GetString(Track, Schema::RigClass).IsEmpty())
				{
					Warning(FString::Printf(TEXT("%s has no Control Rig asset or class, so an import can't find its rig"), *PathOf(Track)));
				}
				ValidateChildren(Track, Schema::SectionAPI, TEXT("section"));
				bool bFirstSection = true;
				for (const pxr::UsdPrim& Section : Track.GetChildren())
				{
					if (HasApi(Section, Schema::SectionAPI))
					{
						ValidateSection(Context, Section, bFirstSection);
						bFirstSection = false;
					}
				}
			}

			void ValidateSection(const FTrackContext& Context, const pxr::UsdPrim& Section, bool bFirstSection)
			{
				Visit(Section, Schema::ChannelPrefix);
				for (const char* Flag : { Schema::Active, Schema::RowEvalDisabled, Schema::Locked })
				{
					const pxr::UsdAttribute Attribute = Section.GetAttribute(pxr::TfToken(Flag));
					if (!Attribute || !Attribute.HasAuthoredValue())
					{
						Warning(FString::Printf(TEXT("%s doesn't record %s, so an import uses the schema's fallback"), *PathOf(Section), UTF8_TO_TCHAR(Flag)));
					}
				}
				const pxr::UsdAttribute Weight = Section.GetAttribute(pxr::TfToken(Schema::Weight));
				if (Weight && Weight.IsAuthored())
				{
					ValidateCurveKeys(Weight, false);
				}

				const pxr::UsdRelationship LayerRelationship = Section.GetRelationship(pxr::TfToken(Schema::Layer));
				pxr::SdfPathVector LayerTargets;
				if (LayerRelationship && LayerRelationship.GetTargets(&LayerTargets) && !LayerTargets.empty() && !LayerPaths.Contains(ToString(LayerTargets[0].GetString())))
				{
					Warning(FString::Printf(TEXT("%s points at anim layer %s, which isn't in the file"), *PathOf(Section), UTF8_TO_TCHAR(LayerTargets[0].GetText())));
				}

				for (const pxr::UsdAttribute& Attribute : GetChannelAttributes(Section))
				{
					if (Context.Kind != EUSDAnimTrackKind::Transform)
					{
						Warning(FString::Printf(TEXT("%s: only Transform sections have channels of their own, so an import ignores it"), *PathOf(Attribute)));
						continue;
					}
					const FString ChannelName = GetChannelName(Attribute);
					if (!Algo::FindByPredicate(TransformSectionChannels, [&ChannelName](const TCHAR* Channel) { return ChannelName.Equals(Channel, ESearchCase::CaseSensitive); }))
					{
						Warning(FString::Printf(TEXT("%s is channel '%s', which a Transform section doesn't have"), *PathOf(Attribute), *ChannelName));
					}
					ValidateChannel(Attribute, pxr::SdfValueTypeNames->Double, TEXT("Transform section"));
				}

				if (const pxr::UsdPrim TimeWarp = Section.GetChild(pxr::TfToken(Schema::TimeWarpPrim)))
				{
					if (HasApi(TimeWarp, Schema::TimeWarpAPI))
					{
						ValidateTimeWarp(TimeWarp);
					}
					else if (!HasAnySequencerAnimApi(TimeWarp))
					{
						Warning(FString::Printf(TEXT("%s isn't a time warp (%s), so an import ignores it"), *PathOf(TimeWarp), UTF8_TO_TCHAR(Schema::TimeWarpAPI)));
					}
				}

				if (const pxr::UsdPrim Controls = Section.GetChild(pxr::TfToken(Schema::ControlsPrim)))
				{
					if (Context.Kind != EUSDAnimTrackKind::ControlRig)
					{
						Warning(FString::Printf(TEXT("%s: only Control Rig sections have controls, so an import ignores them"), *PathOf(Controls)));
					}
					ValidateChildren(Controls, Schema::ControlAPI, TEXT("control"));
					for (const pxr::UsdPrim& Control : Controls.GetChildren())
					{
						if (HasApi(Control, Schema::ControlAPI))
						{
							ValidateControl(Context, Control, bFirstSection);
						}
					}
				}

				if (const pxr::UsdPrim Constraints = Section.GetChild(pxr::TfToken(Schema::ConstraintsPrim)))
				{
					ValidateChildren(Constraints, Schema::ConstraintAPI, TEXT("constraint"));
					for (const pxr::UsdPrim& Constraint : Constraints.GetChildren())
					{
						if (HasApi(Constraint, Schema::ConstraintAPI))
						{
							ValidateConstraint(Context, Constraint, bFirstSection);
						}
					}
				}

				if (Context.Kind == EUSDAnimTrackKind::Attach)
				{
					if (!HasApi(Section, Schema::AttachSectionAPI))
					{
						Warning(FString::Printf(TEXT("%s is an Attach section without %s, so an import uses the default attach rules"), *PathOf(Section), UTF8_TO_TCHAR(Schema::AttachSectionAPI)));
					}
					if (HasTargetApi(Section, Schema::ParentInstance))
					{
						ValidateTarget(Section, Schema::ParentInstance, true);
					}
					else
					{
						Warning(FString::Printf(TEXT("%s is an Attach section without a parent target (%s:%s), so an import can't attach it"),
							*PathOf(Section), UTF8_TO_TCHAR(Schema::TargetAPI), UTF8_TO_TCHAR(Schema::ParentInstance)));
					}
				}
			}

			/** A channel attribute: its type against Expected, its keys and its custom data. */
			void ValidateChannel(const pxr::UsdAttribute& Attribute, const pxr::SdfValueTypeName& Expected, const TCHAR* Owner)
			{
				const pxr::SdfValueTypeName Type = Attribute.GetTypeName();
				const bool bCurve = Type == pxr::SdfValueTypeNames->Float || Type == pxr::SdfValueTypeNames->Double;
				const bool bHeld = Type == pxr::SdfValueTypeNames->Bool || Type == pxr::SdfValueTypeNames->Int || Type == pxr::SdfValueTypeNames->UChar;
				if (!bCurve && !bHeld)
				{
					Warning(FString::Printf(TEXT("%s has the unsupported type %s, so an import reads it as an empty float channel"), *PathOf(Attribute), *TypeName(Type)));
					return;
				}
				if (Type != Expected)
				{
					Warning(FString::Printf(TEXT("%s is a %s attribute, but %s channels are %s"), *PathOf(Attribute), *TypeName(Type), Owner, *TypeName(Expected)));
				}
				ValidateCurveKeys(Attribute, true);
			}

			/** A channel attribute's Sequencer name when bNeedsName; its curve keys are queued for ValidateCurves. */
			void ValidateCurveKeys(const pxr::UsdAttribute& Attribute, bool bNeedsName)
			{
				if (bNeedsName)
				{
					const pxr::VtValue Name = Attribute.GetCustomDataByKey(pxr::TfToken(UE::USDCurves::Keys::Name));
					if (!Name.IsHolding<std::string>())
					{
						Warning(FString::Printf(TEXT("%s has no %s custom data, so an import matches it by its attribute name"), *PathOf(Attribute), UTF8_TO_TCHAR(UE::USDCurves::Keys::Name)));
					}
				}
				CurveJobs.AddDefaulted_GetRef().Attribute = Attribute;
			}

			/** A held attribute with a flag that records whether its default is set: the two must agree. */
			void ValidateDefaultFlag(const pxr::UsdAttribute& Attribute, bool bFlag, const char* FlagName)
			{
				const bool bAuthoredDefault = HasAuthoredDefault(Attribute);
				if (bFlag && !bAuthoredDefault)
				{
					Warning(FString::Printf(TEXT("%s: %s is set, but there is no default value"), *PathOf(Attribute), UTF8_TO_TCHAR(FlagName)));
				}
				else if (!bFlag && bAuthoredDefault)
				{
					Warning(FString::Printf(TEXT("%s has a default value that %s doesn't record, so an import ignores it"), *PathOf(Attribute), UTF8_TO_TCHAR(FlagName)));
				}
			}

			void ValidateControl(const FTrackContext& Context, const pxr::UsdPrim& Control, bool bFirstSection)
			{
				Visit(Control, Schema::ChannelPrefix);
				const FString ControlName = GetString(Control, Schema::Name);
				if (ControlName.IsEmpty())
				{
					Warning(FString::Printf(TEXT("%s has no control name, so an import can't find its control"), *PathOf(Control)));
				}
				ERigControlType ControlType = ERigControlType::Transform;
				const int64 TypeValue = StaticEnum<ERigControlType>()->GetValueByNameString(GetToken(Control, Schema::ControlType));
				const bool bKnownType = TypeValue != INDEX_NONE;
				if (bKnownType)
				{
					ControlType = static_cast<ERigControlType>(TypeValue);
				}
				const ERigControlAnimationType AnimationType = GetEnum(Control, Schema::AnimationType, ERigControlAnimationType::AnimationControl);

				pxr::SdfValueTypeName Expected = pxr::SdfValueTypeNames->Float;
				if (ControlType == ERigControlType::Bool)
				{
					Expected = pxr::SdfValueTypeNames->Bool;
				}
				else if (ControlType == ERigControlType::Integer)
				{
					Expected = pxr::SdfValueTypeNames->Int;
				}
				const FString Owner = FString::Printf(TEXT("%s control"), *EnumName(ControlType));
				const TArray<FString> Suffixes = GetChannelSuffixes(ControlType);
				TSet<FString> ChannelNames;
				for (const pxr::UsdAttribute& Attribute : GetChannelAttributes(Control))
				{
					const FString ChannelName = GetChannelName(Attribute);
					if (ChannelNames.Contains(ChannelName))
					{
						Warning(FString::Printf(TEXT("%s is a second '%s' channel"), *PathOf(Attribute), *ChannelName));
					}
					ChannelNames.Add(ChannelName);

					if (!ControlName.IsEmpty())
					{
						const bool bSingleChannel = ChannelName.Equals(ControlName, ESearchCase::CaseSensitive);
						if (!bSingleChannel && !ChannelName.StartsWith(ControlName + TEXT("."), ESearchCase::CaseSensitive))
						{
							Warning(FString::Printf(TEXT("%s is channel '%s', which isn't a channel of control '%s'"), *PathOf(Attribute), *ChannelName, *ControlName));
						}
						else if (bKnownType && !Suffixes.Contains(bSingleChannel ? FString() : ChannelName.RightChop(ControlName.Len())))
						{
							Warning(FString::Printf(TEXT("%s is channel '%s', which a %s doesn't have"), *PathOf(Attribute), *ChannelName, *Owner));
						}
					}
					const bool bByteChannel = Attribute.GetTypeName() == pxr::SdfValueTypeNames->UChar;
					ValidateChannel(Attribute, ControlType == ERigControlType::Integer && bByteChannel ? pxr::SdfValueTypeNames->UChar : Expected, *Owner);
					const pxr::VtValue EnumPath = Attribute.GetCustomDataByKey(pxr::TfToken(UE::USDCurves::Keys::Enum));
					if (bByteChannel && EnumPath.IsHolding<std::string>())
					{
						ValidateEnumValues(Attribute, ToString(EnumPath.UncheckedGet<std::string>()));
					}
				}

				if (const pxr::UsdPrim Space = Control.GetChild(pxr::TfToken(Schema::SpaceSwitchPrim)))
				{
					if (HasApi(Space, Schema::SpaceSwitchAPI))
					{
						ValidateSpaceSwitch(Context, Space, ControlType, AnimationType, bFirstSection);
					}
					else if (!HasAnySequencerAnimApi(Space))
					{
						Warning(FString::Printf(TEXT("%s isn't a space channel (%s), so an import ignores it"), *PathOf(Space), UTF8_TO_TCHAR(Schema::SpaceSwitchAPI)));
					}
				}
			}

			/** The keys of an enum control's byte channel, against the enum when this editor has it. */
			void ValidateEnumValues(const pxr::UsdAttribute& Attribute, const FString& EnumPath)
			{
				const UEnum* Enum = FindObject<UEnum>(nullptr, EnumPath);
				if (!Enum)
				{
					return;
				}
				std::vector<double> Times;
				Attribute.GetTimeSamples(&Times);
				for (const double Time : Times)
				{
					const pxr::VtValue Value = GetValue(Attribute, pxr::UsdTimeCode(Time));
					if (Value.IsHolding<unsigned char>() && !Enum->IsValidEnumValue(Value.UncheckedGet<unsigned char>()))
					{
						Warning(FString::Printf(TEXT("%s has %d at %g, which isn't a value of %s"), *PathOf(Attribute), static_cast<int32>(Value.UncheckedGet<unsigned char>()), Time, *EnumPath));
						return;
					}
				}
			}

			/** Whether a space string is Parent, World or <element type>/<element name>. */
			static bool IsValidSpace(const pxr::VtValue& Value)
			{
				if (!Value.IsHolding<std::string>())
				{
					return false;
				}
				const FString Space = ToString(Value.UncheckedGet<std::string>());
				if (Space.Equals(Schema::ParentSpace, ESearchCase::CaseSensitive) || Space.Equals(Schema::WorldSpace, ESearchCase::CaseSensitive))
				{
					return true;
				}
				FString ElementType;
				FString ElementName;
				if (!Space.Split(TEXT("/"), &ElementType, &ElementName) || ElementName.IsEmpty())
				{
					return false;
				}
				return Algo::FindByPredicate(SpaceElementTypes, [&ElementType](const TCHAR* Type) { return ElementType.Equals(Type, ESearchCase::CaseSensitive); }) != nullptr;
			}

			void ValidateSpaceSwitch(const FTrackContext& Context, const pxr::UsdPrim& Space, ERigControlType ControlType, ERigControlAnimationType AnimationType, bool bFirstSection)
			{
				Visit(Space);
				if (Context.Kind != EUSDAnimTrackKind::ControlRig || !bFirstSection || !IsTransformControl(ControlType) || AnimationType == ERigControlAnimationType::AnimationChannel)
				{
					Warning(FString::Printf(TEXT("%s: Sequencer keeps space channels only on the transform controls, other than animation channels, of a Control Rig track's first section"),
						*PathOf(Space)));
				}
				const pxr::UsdAttribute Attribute = Space.GetAttribute(pxr::TfToken(Schema::Space));
				if (!Attribute || !Attribute.IsAuthored())
				{
					return;
				}
				bool bHasDefault = false;
				GetDefault(Space, Schema::SpaceHasDefault, bHasDefault);
				ValidateDefaultFlag(Attribute, bHasDefault, Schema::SpaceHasDefault);

				if (HasAuthoredDefault(Attribute) && !IsValidSpace(GetValue(Attribute)))
				{
					Warning(FString::Printf(TEXT("%s has a default space that isn't Parent, World or <ElementType>/<Name>"), *PathOf(Attribute)));
				}
				std::vector<double> Times;
				Attribute.GetTimeSamples(&Times);
				for (const double Time : Times)
				{
					if (!IsValidSpace(GetValue(Attribute, pxr::UsdTimeCode(Time))))
					{
						Warning(FString::Printf(TEXT("%s has a space at %g that isn't Parent, World or <ElementType>/<Name>, where the element type is Bone, Null, Control, Reference or Socket"),
							*PathOf(Attribute), Time));
						break;
					}
				}
			}

			void ValidateConstraint(const FTrackContext& Context, const pxr::UsdPrim& Constraint, bool bFirstSection)
			{
				Visit(Constraint);
				if (!bFirstSection)
				{
					Warning(FString::Printf(TEXT("%s isn't on the first section of its track, where Sequencer keeps constraint channels"), *PathOf(Constraint)));
				}

				const EUSDAnimConstraintType Type = GetEnum(Constraint, Schema::Type, EUSDAnimConstraintType::Parent);
				TArray<const char*> Fields = { Schema::MaintainOffset, Schema::DynamicOffset, Schema::OffsetTranslation, Schema::OffsetRotation, Schema::OffsetScale, Schema::Active };
				switch (Type)
				{
				case EUSDAnimConstraintType::Translation:
				case EUSDAnimConstraintType::Rotation:
				case EUSDAnimConstraintType::Scale:
					Fields.Add(Schema::AxisFilter);
					break;
				case EUSDAnimConstraintType::Parent:
					Fields.Append({ Schema::TranslationFilter, Schema::RotationFilter, Schema::ScaleFilter, Schema::Scaling });
					break;
				case EUSDAnimConstraintType::LookAt:
					Fields.Add(Schema::LookAtAxis);
					break;
				default:
					break;
				}
				for (const char* Field : Fields)
				{
					const pxr::UsdAttribute Attribute = Constraint.GetAttribute(pxr::TfToken(Field));
					if (!Attribute || !Attribute.IsAuthored())
					{
						Warning(FString::Printf(TEXT("%s is a %s constraint without %s, so an import uses the schema's fallback"), *PathOf(Constraint), *EnumName(Type), UTF8_TO_TCHAR(Field)));
					}
				}
				const pxr::UsdAttribute Active = Constraint.GetAttribute(pxr::TfToken(Schema::Active));
				if (Active && Active.IsAuthored())
				{
					bool bHasDefault = false;
					GetDefault(Constraint, Schema::ActiveHasDefault, bHasDefault);
					ValidateDefaultFlag(Active, bHasDefault, Schema::ActiveHasDefault);
					ValidateCurveKeys(Active, false);
				}

				ValidateConstraintChild(Context, Constraint);
				if (HasTargetApi(Constraint, Schema::ParentInstance))
				{
					ValidateTarget(Constraint, Schema::ParentInstance, false);
				}
				else
				{
					Warning(FString::Printf(TEXT("%s has no parent target (%s:%s), so an import can't recreate it"), *PathOf(Constraint), UTF8_TO_TCHAR(Schema::TargetAPI), UTF8_TO_TCHAR(Schema::ParentInstance)));
				}
			}

			/** An import constrains the object of the constraint's own track, so the child must name that object's kind. */
			void ValidateConstraintChild(const FTrackContext& Context, const pxr::UsdPrim& Constraint)
			{
				const bool bHasChild = HasTargetApi(Constraint, Schema::ChildInstance);
				const std::string Prefix = std::string(PropertyNamespace) + Schema::ChildInstance;
				const EUSDAnimTargetKind Kind = bHasChild ? GetEnum(Constraint, Prefix + ":" + Schema::TargetKind, EUSDAnimTargetKind::Component) : EUSDAnimTargetKind::Component;
				if (Context.Kind == EUSDAnimTrackKind::ControlRig || Context.Kind == EUSDAnimTrackKind::Transform)
				{
					const EUSDAnimTargetKind Expected = Context.Kind == EUSDAnimTrackKind::ControlRig ? EUSDAnimTargetKind::Control : EUSDAnimTargetKind::Component;
					if (Kind != Expected)
					{
						Error(FString::Printf(TEXT("%s's child is a %s target, but on a %s track an import constrains the track's %s"), *PathOf(Constraint), *EnumName(Kind),
							*EnumName(Context.Kind), Context.Kind == EUSDAnimTrackKind::ControlRig ? TEXT("controls") : TEXT("component")));
					}
				}
				if (!bHasChild)
				{
					Warning(FString::Printf(TEXT("%s has no child target (%s:%s)"), *PathOf(Constraint), UTF8_TO_TCHAR(Schema::TargetAPI), UTF8_TO_TCHAR(Schema::ChildInstance)));
					return;
				}
				if (Kind == EUSDAnimTargetKind::Control && GetString(Constraint, Prefix + ":" + Schema::TargetControl).IsEmpty())
				{
					Warning(FString::Printf(TEXT("%s has no child control, so an import can't recreate it"), *PathOf(Constraint)));
				}

				const pxr::UsdRelationship Relationship = Constraint.GetRelationship(pxr::TfToken(Prefix));
				pxr::SdfPathVector Targets;
				const pxr::UsdPrim& Owner = Context.Kind == EUSDAnimTrackKind::ControlRig ? Context.Track : Context.Public;
				if (Owner && Relationship && Relationship.GetTargets(&Targets) && !Targets.empty() && Targets[0] != Owner.GetPath())
				{
					Warning(FString::Printf(TEXT("%s's child points at %s, not at %s, which owns the constraint"), *PathOf(Constraint), UTF8_TO_TCHAR(Targets[0].GetText()), *PathOf(Owner)));
				}
			}

			/** A target reference: a prim of the file or a binding GUID, plus what its kind needs. Attach parents are components on their character's actor binding. */
			void ValidateTarget(const pxr::UsdPrim& Prim, const char* Instance, bool bAttachParent)
			{
				const std::string Prefix = std::string(PropertyNamespace) + Instance;
				const std::string PropertyPrefix = Prefix + ":";
				const FString What = bAttachParent ? FString(TEXT("attach parent")) : UTF8_TO_TCHAR(Instance);

				const pxr::UsdRelationship Relationship = Prim.GetRelationship(pxr::TfToken(Prefix));
				pxr::SdfPathVector Targets;
				const bool bHasPrim = Relationship && Relationship.GetTargets(&Targets) && !Targets.empty();
				const FTargetPrim* Target = bHasPrim ? TargetPrims.Find(ToString(Targets[0].GetString())) : nullptr;
				if (bHasPrim && !Target)
				{
					Warning(FString::Printf(TEXT("%s.%s points at %s, which isn't a character, component or Control Rig track of the file"),
						*PathOf(Prim), UTF8_TO_TCHAR(Prefix.c_str()), UTF8_TO_TCHAR(Targets[0].GetText())));
				}
				const FString BindingGuid = GetString(Prim, PropertyPrefix + Schema::TargetBindingGuid);
				FGuid Guid;
				if (!Target && !(FGuid::Parse(BindingGuid, Guid) && Guid.IsValid()))
				{
					Warning(FString::Printf(TEXT("%s's %s has no prim in the file and no binding GUID, so an import can't find it"), *PathOf(Prim), *What));
				}

				const EUSDAnimTargetKind Kind = GetEnum(Prim, PropertyPrefix + Schema::TargetKind, EUSDAnimTargetKind::Component);
				if (Kind == EUSDAnimTargetKind::Control)
				{
					if (GetString(Prim, PropertyPrefix + Schema::TargetControl).IsEmpty())
					{
						Warning(FString::Printf(TEXT("%s's %s is a control target without a control name"), *PathOf(Prim), *What));
					}
					if (Target && Target->Kind != ETargetPrimKind::ControlRigTrack)
					{
						Warning(FString::Printf(TEXT("%s's %s is a control target, but it points at %s, which isn't a Control Rig track"), *PathOf(Prim), *What, UTF8_TO_TCHAR(Targets[0].GetText())));
					}
					else if (!Target && GetString(Prim, PropertyPrefix + Schema::TargetControlRig).IsEmpty())
					{
						Warning(FString::Printf(TEXT("%s's %s is a control target without a Control Rig"), *PathOf(Prim), *What));
					}
				}
				else if (Target && (Target->Kind == ETargetPrimKind::ControlRigTrack || Target->Kind == ETargetPrimKind::Track))
				{
					Warning(FString::Printf(TEXT("%s's %s is a component target, but it points at track %s"), *PathOf(Prim), *What, UTF8_TO_TCHAR(Targets[0].GetText())));
				}

				if (!bAttachParent)
				{
					return;
				}
				if (Kind != EUSDAnimTargetKind::Component)
				{
					Warning(FString::Printf(TEXT("%s's attach parent is a %s target; attach parents are components"), *PathOf(Prim), *EnumName(Kind)));
				}
				if (Target && !Target->CharacterBindingGuid.Equals(BindingGuid, ESearchCase::IgnoreCase))
				{
					Warning(FString::Printf(TEXT("%s's attach parent has the binding GUID '%s', not the actor binding of its character (%s), which an attach parent needs"),
						*PathOf(Prim), *BindingGuid, *Target->CharacterBindingGuid));
				}
			}

			void ValidateTimeWarp(const pxr::UsdPrim& TimeWarp)
			{
				Visit(TimeWarp);
				const EUSDAnimTimeWarpType Type = GetEnum(TimeWarp, Schema::Type, EUSDAnimTimeWarpType::FixedPlayRate);
				const pxr::UsdAttribute Curve = TimeWarp.GetAttribute(pxr::TfToken(Schema::Curve));
				const bool bHasCurve = Curve && Curve.IsAuthored();
				if ((Type == EUSDAnimTimeWarpType::PlayRateCurve || Type == EUSDAnimTimeWarpType::TimeWarpCurve) && !bHasCurve)
				{
					Warning(FString::Printf(TEXT("%s is a %s time warp without a curve"), *PathOf(TimeWarp), *EnumName(Type)));
				}
				if (bHasCurve)
				{
					ValidateCurveKeys(Curve, false);
				}
			}

			void ValidateBakedRig(const pxr::UsdPrim& BakedRig, const TMap<FString, FRigTrack>& RigTracks)
			{
				Visit(BakedRig);
				const FRigTrack* RigTrack = nullptr;
				const pxr::UsdRelationship Relationship = BakedRig.GetRelationship(pxr::TfToken(Schema::BakedTrack));
				pxr::SdfPathVector Targets;
				if (!Relationship || !Relationship.GetTargets(&Targets) || Targets.empty())
				{
					Warning(FString::Printf(TEXT("%s has no %s, so an import can't key from its controls"), *PathOf(BakedRig), UTF8_TO_TCHAR(Schema::BakedTrack)));
				}
				else
				{
					RigTrack = RigTracks.Find(ToString(Targets[0].GetString()));
					if (!RigTrack)
					{
						Warning(FString::Printf(TEXT("%s points at %s, which isn't a Control Rig track of the same component"), *PathOf(BakedRig), UTF8_TO_TCHAR(Targets[0].GetText())));
					}
				}
				ValidateBakedSamples(BakedRig.GetAttribute(pxr::TfToken(Schema::BakedComponentTransform)), true);

				ValidateChildren(BakedRig, Schema::BakedControlAPI, TEXT("baked control"));
				TArray<FString> ControlLines;
				TSet<FString> ControlNames;
				for (const pxr::UsdPrim& Control : BakedRig.GetChildren())
				{
					if (!HasApi(Control, Schema::BakedControlAPI))
					{
						continue;
					}
					Visit(Control, Schema::BakedValue);
					const FString Name = GetString(Control, Schema::Name);
					if (ControlNames.Contains(Name))
					{
						Warning(FString::Printf(TEXT("%s is a second baked control named '%s'"), *PathOf(Control), *Name));
					}
					ControlNames.Add(Name);
					const FString TypeToken = GetToken(Control, Schema::ControlType);
					ControlLines.Add(Name + TEXT("|") + TypeToken);
					const ERigControlType ControlType = GetEnum(Control, Schema::ControlType, ERigControlType::Transform);
					if (IsTransformControl(ControlType))
					{
						ValidateBakedTransformControl(Control);
					}
					else
					{
						ValidateBakedValueControl(Control, ControlType);
					}
				}

				if (!RigTrack || RigTrack->ControlCount == INDEX_NONE)
				{
					return;
				}
				if (ControlLines.Num() > RigTrack->ControlCount)
				{
					Warning(FString::Printf(TEXT("%s has %d baked controls, more than the %d controls of its track's rig"), *PathOf(BakedRig), ControlLines.Num(), RigTrack->ControlCount));
				}
				else if (ControlLines.Num() == RigTrack->ControlCount && !RigTrack->ControlsHash.IsEmpty() && ComputeControlsHash(MoveTemp(ControlLines)) != RigTrack->ControlsHash)
				{
					Warning(FString::Printf(TEXT("The baked controls of %s don't match the controlsHash of %s"), *PathOf(BakedRig), UTF8_TO_TCHAR(Targets[0].GetText())));
				}
			}

			void ValidateBakedTransformControl(const pxr::UsdPrim& Control)
			{
				if (Control.GetTypeName() != pxr::TfToken("Xform"))
				{
					Warning(FString::Printf(TEXT("%s is a baked transform control, which other tools read from an Xform prim"), *PathOf(Control)));
				}
				pxr::VtTokenArray OpOrder;
				GetDefault(Control, pxr::UsdGeomTokens->xformOpOrder.GetString(), OpOrder);
				if (OpOrder.size() != 2 || OpOrder[0] != pxr::UsdGeomXformOpTypes->resetXformStack || OpOrder[1] != TransformOpName())
				{
					Warning(FString::Printf(TEXT("%s doesn't have xformOpOrder [\"!resetXformStack!\", \"xformOp:transform\"], so other tools don't put it in world space"), *PathOf(Control)));
				}
				const pxr::UsdAttribute Matrix = Control.GetAttribute(TransformOpName());
				if (!Matrix || (Matrix.GetNumTimeSamples() == 0 && !HasAuthoredDefault(Matrix)))
				{
					if (Header.BakeFrameCount > 0)
					{
						Warning(FString::Printf(TEXT("%s has no baked transforms"), *PathOf(Control)));
					}
					return;
				}
				const pxr::TfType ValueType = GetValueType(Matrix);
				if (ValueType != pxr::TfType::Find<pxr::GfMatrix4d>())
				{
					Error(FString::Printf(TEXT("%s holds %s values, which an import can't read as a baked transform"), *PathOf(Matrix), *TypeName(ValueType)));
					return;
				}
				ValidateBakedSamples(Matrix, true);
			}

			void ValidateBakedValueControl(const pxr::UsdPrim& Control, ERigControlType ControlType)
			{
				const pxr::UsdAttribute Value = Control.GetAttribute(pxr::TfToken(Schema::BakedValue));
				if (!Value || (Value.GetNumTimeSamples() == 0 && !HasAuthoredDefault(Value)))
				{
					if (Header.BakeFrameCount > 0)
					{
						Warning(FString::Printf(TEXT("%s has no baked values"), *PathOf(Control)));
					}
					return;
				}
				pxr::TfType Expected = pxr::TfType::Find<float>();
				if (ControlType == ERigControlType::Bool)
				{
					Expected = pxr::TfType::Find<bool>();
				}
				else if (ControlType == ERigControlType::Integer)
				{
					Expected = pxr::TfType::Find<int>();
				}
				else if (ControlType == ERigControlType::Vector2D)
				{
					Expected = pxr::TfType::Find<pxr::GfVec2f>();
				}
				const pxr::TfType ValueType = GetValueType(Value);
				const bool bReadable = ValueType == pxr::TfType::Find<float>() || ValueType == pxr::TfType::Find<bool>() || ValueType == pxr::TfType::Find<int>()
					|| ValueType == pxr::TfType::Find<pxr::GfVec2f>();
				if (!bReadable)
				{
					Error(FString::Printf(TEXT("%s holds %s values, which an import can't read as a control value"), *PathOf(Value), *TypeName(ValueType)));
					return;
				}
				if (ValueType != Expected)
				{
					Warning(FString::Printf(TEXT("%s holds %s values, but a %s control's are %s"), *PathOf(Value), *TypeName(ValueType), *EnumName(ControlType), *TypeName(Expected)));
				}
				ValidateBakedSamples(Value, true);
			}

			/** A character or component's baked transforms: matrix values at baked frames. */
			void ValidateBakedTransforms(const pxr::UsdAttribute& Attribute)
			{
				if (!Attribute || (Attribute.GetNumTimeSamples() == 0 && !HasAuthoredDefault(Attribute)))
				{
					return;
				}
				const pxr::TfType ValueType = GetValueType(Attribute);
				if (ValueType != pxr::TfType::Find<pxr::GfMatrix4d>())
				{
					Error(FString::Printf(TEXT("%s holds %s values, which an import can't read as a baked transform"), *PathOf(Attribute), *TypeName(ValueType)));
					return;
				}
				ValidateBakedSamples(Attribute, false);
			}

			/** Baked samples sit on the baked frames, inside the export range; baked controls have one per frame. */
			void ValidateBakedSamples(const pxr::UsdAttribute& Attribute, bool bOnePerFrame)
			{
				if (!Attribute)
				{
					return;
				}
				std::vector<double> Times;
				Attribute.GetTimeSamples(&Times);
				if (Times.empty())
				{
					return;
				}
				const int32 NumSamples = static_cast<int32>(Times.size());
				if (bOnePerFrame && NumSamples != Header.BakeFrameCount)
				{
					Warning(FString::Printf(TEXT("%s has %d samples for %d baked frames"), *PathOf(Attribute), NumSamples, Header.BakeFrameCount));
				}
				for (int32 Index = 0; Index < NumSamples; ++Index)
				{
					if (Index >= Header.BakeFrameCount || !FMath::IsNearlyEqual(Times[Index], Header.GetBakeTime(Index).AsDecimal(), 1e-4))
					{
						Error(FString::Printf(TEXT("%s has a sample at %g, which isn't a baked frame, so an import reads its samples at other frames"), *PathOf(Attribute), Times[Index]));
						break;
					}
				}
				for (const double Time : Times)
				{
					pxr::VtValue Value;
					if (!Attribute.Get(&Value, pxr::UsdTimeCode(Time)) || Value.IsEmpty())
					{
						Warning(FString::Printf(TEXT("%s has a sample at %g that can't be read, so an import holds the sample before it"), *PathOf(Attribute), Time));
						break;
					}
				}
				if (Times.front() < Header.ExportStart - 1.0 || Times.back() > Header.ExportEnd + 1.0)
				{
					Warning(FString::Printf(TEXT("%s has samples outside the export range [%d, %d]"), *PathOf(Attribute), Header.ExportStart, Header.ExportEnd));
				}
			}

			/** Checks every queued channel attribute with USDCurves in parallel, then reports the findings in queue order. */
			void ValidateCurves()
			{
				ParallelFor(CurveJobs.Num(), [&Jobs = CurveJobs](int32 Index)
				{
					FScopedUsdAllocs UsdAllocs;
					FCurveJob& Job = Jobs[Index];
					UE::USDCurves::ValidateCurveAttribute(Job.Attribute, Job.Errors, Job.Warnings);
				}, Schema::IsParallelIOEnabled() ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread);

				for (const FCurveJob& Job : CurveJobs)
				{
					for (const FString& Message : Job.Errors)
					{
						Error(Message);
					}
					for (const FString& Message : Job.Warnings)
					{
						Warning(Message);
					}
				}
			}

			/** Prims with a SequencerAnimUSD API that the walk didn't reach, which an import never reads. */
			void ValidateUnvisited()
			{
				for (const pxr::UsdPrim& Prim : Stage->Traverse())
				{
					if (Visited.count(Prim.GetPath()) != 0)
					{
						continue;
					}
					for (const pxr::TfToken& Applied : Prim.GetAppliedSchemas())
					{
						if (StartsWith(Applied.GetString(), SchemaPrefix))
						{
							Warning(FString::Printf(TEXT("%s has %s but isn't where SequencerAnimUSD reads it, so an import ignores it"), *PathOf(Prim), UTF8_TO_TCHAR(Applied.GetText())));
							break;
						}
					}
				}
			}

			pxr::UsdStageRefPtr Stage;
			FUSDAnimMessages& Messages;
			/** The header's rates, ranges, bake frames and character names, with the reader's defaults for what's missing. */
			FUSDAnimHeader Header;
			bool bHasCharacterList = false;
			TMap<FString, FTargetPrim> TargetPrims;
			TSet<FString> LayerPaths;
			std::set<pxr::SdfPath> Visited;
			TArray<FCurveJob> CurveJobs;
		};
	}
#endif // USE_USD_SDK

	void ValidateStage(const UE::FUsdStage& InStage, FUSDAnimMessages& OutMessages)
	{
#if USE_USD_SDK
		FString Error;
		if (!Schema::AreSchemasRegistered(Error))
		{
			OutMessages.Errors.Add(Error);
			return;
		}

		FScopedUsdAllocs UsdAllocs;
		const pxr::UsdStageRefPtr Stage{InStage};
		if (!Stage)
		{
			OutMessages.Errors.Add(TEXT("There is no USD stage to validate."));
			return;
		}
		ValidatorPrivate::FStageValidator Validator(Stage, OutMessages);
		Validator.Validate();
#else
		OutMessages.Errors.Add(TEXT("USD isn't available on this platform."));
#endif // USE_USD_SDK
	}

	bool ValidateFile(const FString& FilePath, FUSDAnimMessages& OutMessages)
	{
		const UE::FUsdStage Stage = OpenFileStage(FilePath, OutMessages);
		if (!Stage)
		{
			return false;
		}
		ValidateStage(Stage, OutMessages);
		return true;
	}
}
