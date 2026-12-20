// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "UObject/Object.h"
#include "UObject/UnrealType.h"
#include "Misc/Guid.h"
#include "MaterialExpressionIO.h"
#include "MaterialValueType.h"
#include "MaterialRecursionGuard.h"
//#include "MaterialCompiler.h"

#include "MaterialExpression.generated.h"

#define UE_API MATERIALBUILD_API

class IMaterialCachedExpressionAnalysis;
class UMaterial;
class UMaterialFunctionInterface;
class UMaterialParameterCollection;
class UTexture;
class UTextureCollection;
struct FGraphActionMenuBuilder;
struct FMaterialLayersFunctionsRuntimeData;
struct FPropertyChangedEvent;
struct FMaterialParameterMetadata;
struct FMaterialShadingModelField;
struct FSubstrateMaterialInfo;
struct FSubstrateOperator;

class UMaterialExpression;
class UMaterialExpressionComment;
class FMaterialExpressionKey;

enum EEdGraphPinDirection : int;
enum class EMaterialParameterType : uint8;

class FMaterialEmitter;

namespace MIR
{
	struct FValue;
}

struct FSubstrateTranslatorDataInterface;

// Reflection mirrors of the structs in MaterialExpressionIO.h: UHT reads these, the compiler reads those. ScriptPackage=Engine
// puts them in /Script/Engine, where saved data expects them.
#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FExpressionInput
{
	/** UMaterial expression that this input is connected to, or NULL if not connected. */
	UPROPERTY()
	TObjectPtr<class UMaterialExpression> Expression;

	/** Index into Expression's outputs array that this input is connected to. */
	UPROPERTY()
	int32 OutputIndex;

	/** 
	 * optional FName of the input.  
	 * Note that this is the only member which is not derived from the output currently connected. 
	 */
	UPROPERTY()
	FName InputName;


	UPROPERTY()
	int32 Mask;

	UPROPERTY()
	int32 MaskR;

	UPROPERTY()
	int32 MaskG;

	UPROPERTY()
	int32 MaskB;

	UPROPERTY()
	int32 MaskA;
};

USTRUCT(noexport, ScriptPackage=Engine)
struct FMaterialAttributesInput : public FExpressionInput
{
	UPROPERTY(transient)
	int64 PropertyConnectedMask;
};

#endif

#if !CPP      //noexport struct
/** Struct that represents an expression's output. */
USTRUCT(noexport, ScriptPackage=Engine)
struct FExpressionOutput
{
	UPROPERTY()
	FName OutputName;

	UPROPERTY()
	int32 Mask;

	UPROPERTY()
	int32 MaskR;

	UPROPERTY()
	int32 MaskG;

	UPROPERTY()
	int32 MaskB;

	UPROPERTY()
	int32 MaskA;
};
#endif

// Material input structs; the C++ types are in MaterialExpressionIO.h
#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FMaterialInput
{
	/** Material expression that this input is connected to, or NULL if not connected. */
	UPROPERTY()
	TObjectPtr<class UMaterialExpression> Expression;

	/** Index into Expression's outputs array that this input is connected to. */
	UPROPERTY()
	int32 OutputIndex;

	/** 
	 * Optional name of the input.  
	 * Note that this is the only member which is not derived from the output currently connected. 
	 */
	UPROPERTY()
	FName InputName;

	UPROPERTY()
	int32 Mask;

	UPROPERTY()
	int32 MaskR;

	UPROPERTY()
	int32 MaskG;

	UPROPERTY()
	int32 MaskB;

	UPROPERTY()
	int32 MaskA;
};
#endif

#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FColorMaterialInput : public FMaterialInput
{
	UPROPERTY()
	uint32 UseConstant : 1;

	UPROPERTY()
	FLinearColor Constant;

	FColorMaterialInput() :
		UseConstant(0) {}
};
#endif

#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FScalarMaterialInput : public FMaterialInput
{
	UPROPERTY()
	uint32 UseConstant : 1;

	UPROPERTY()
	float Constant;

	FScalarMaterialInput() :
		UseConstant(0) {}
};
#endif

#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FShadingModelMaterialInput : public FMaterialInput
{
	// No support for constant
};
#endif

#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FSubstrateMaterialInput : public FMaterialInput
{
	// No support for constant
};
#endif

#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FVectorMaterialInput : public FMaterialInput
{
	UPROPERTY()
	uint32 UseConstant : 1;

	UPROPERTY()
	FVector3f Constant;

	FVectorMaterialInput() :
		UseConstant(0) {}
};
#endif

#if !CPP      //noexport struct
USTRUCT(noexport, ScriptPackage=Engine)
struct FVector2MaterialInput : public FMaterialInput
{
	UPROPERTY()
	uint32 UseConstant : 1;

	UPROPERTY()
	float ConstantX=0.0f;

	UPROPERTY()
	float ConstantY=0.0f;

	FVector2MaterialInput() :
		UseConstant(0) {}
};
#endif

enum class EMaterialExpressionSetParameterValueFlags : uint32
{
	None = 0u,
	SendPostEditChangeProperty = (1u << 0), // Send PostEditChangeProperty events for all properties that are modified
	NoUpdateExpressionGuid = (1u << 1), // By default ExpressionGUI will be updated for static parameters
	AssignGroupAndSortPriority  = (1u << 2), //  Update the Group and SortPriority along with parameter value
};
ENUM_CLASS_FLAGS(EMaterialExpressionSetParameterValueFlags);

UENUM(BlueprintType, ScriptPackage=Engine)
enum class EMaterialExpressionPrecision : uint8
{
	Default UMETA(DisplayName = "Default"),
	Full UMETA(DisplayName = "Full precision"),
	Half UMETA(DisplayName = "Half precision")
};

UCLASS(abstract, Optional, BlueprintType, Config=MaterialExpressions, hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpression : public UObject
{
	GENERATED_UCLASS_BODY()

	static constexpr int32 CompileExecutionOutputIndex = -2;

	UPROPERTY(BlueprintReadWrite, Category = MaterialEditing)
	int32 MaterialExpressionEditorX;

	UPROPERTY(BlueprintReadWrite, Category = MaterialEditing)
	int32 MaterialExpressionEditorY;

	/** If exists, expresssion containing this expression within its subgraph. */
	UPROPERTY()
	TObjectPtr<UMaterialExpression> SubgraphExpression;

	/** Text of last error for this expression */
	FString LastErrorText;

	/** GUID to uniquely identify this node, to help the tutorials out */
	UPROPERTY()
	FGuid MaterialExpressionGuid;

	/** 
	 * The material that this expression is currently being compiled in.  
	 * This is not necessarily the object which owns this expression, for example a preview material compiling a material function's expressions.
	 */
	UPROPERTY()
	TObjectPtr<class UMaterial> Material;

	/** 
	 * The material function that this expression is being used with, if any.
	 * This will be NULL if the expression belongs to a function that is currently being edited, 
	 */
	UPROPERTY()
	TObjectPtr<class UMaterialFunction> Function;

	/** A description that level designers can add (shows in the material editor UI). */
	UPROPERTY(EditAnywhere, Category=MaterialExpression, meta=(MultiLine=true, DisplayAfter = "SortPriority"))
	FString Desc;

	/** Per node precision override.  Requires new material translator and platform with half precision support. */
	UPROPERTY(EditAnywhere, Category=MaterialExpression, meta=(DisplayAfter = "Desc"))
	EMaterialExpressionPrecision Precision;

	/** If true, the material editor updates the expression's preview in realtime. */
	UPROPERTY()
	uint32 bRealtimePreview:1;

	/** If true, we should update the preview next render. This is set when changing bRealtimePreview. */
	UPROPERTY(transient)
	uint32 bNeedToUpdatePreview:1;

	/** Indicates that this is a 'parameter' type of expression and should always be loaded (ie not cooked away) because we might want the default parameter. */
	UPROPERTY()
	uint8 bIsParameterExpression : 1;

	/** If true, the comment bubble will be visible in the graph editor */
	UPROPERTY()
	uint32 bCommentBubbleVisible:1;

	/** If true, use the output name as the label for the pin */
	UPROPERTY()
	uint32 bShowOutputNameOnPin:1;

	/** If true, changes the pin color to match the output mask */
	UPROPERTY()
	uint32 bShowMaskColorsOnPin:1;

	/** If true, do not render the preview window for the expression */
	UPROPERTY()
	uint32 bHidePreviewWindow:1;

	/** If true, show a collapsed version of the node */
	UPROPERTY()
	uint32 bCollapsed:1;

	/** Whether the node represents an input to the shader or not.  Used to color the node's background. */
	UPROPERTY(config)
	uint32 bShaderInputData:1;

	/** Whether to draw the expression's inputs. */
	UPROPERTY()
	uint32 bShowInputs:1;

	/** Whether to draw the expression's outputs. */
	UPROPERTY()
	uint32 bShowOutputs:1;

	/** Localized categories to sort this expression into... */
	UPROPERTY(config)
	TArray<FText> MenuCategories;

	/** The expression's outputs, which are set in default properties by derived classes. */
	UPROPERTY()
	TArray<FExpressionOutput> Outputs;

	//~ Begin UObject Interface.
	UE_API virtual void PostInitProperties() override;
	UE_API virtual void PostLoad() override;
	UE_API virtual void PostDuplicate(bool bDuplicateForPIE) override;
#if WITH_EDITOR
	UE_API virtual void PreEditChange(FProperty* PropertyAboutToChange) override;
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API virtual void PostEditImport() override;
	UE_API virtual bool CanEditChange( const FProperty* InProperty ) const override;
	
	UE_API virtual bool Modify( bool bAlwaysMarkDirty=true ) override;
#endif // WITH_EDITOR
	UE_API virtual void Serialize( FStructuredArchive::FRecord Record ) override;
	//~ End UObject Interface.

#if WITH_EDITORONLY_DATA
	UE_API UObject* GetAssetOwner() const;
	UE_API FString GetAssetPathName() const;
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	/**
	 * Create the new shader code chunk needed for the Abs expression
	 *
	 * @param	Compiler - UMaterial compiler that knows how to handle this expression.
	 * @return	Index to the new FMaterialCompiler::CodeChunk entry for this expression
	 */	
	UE_API virtual int32 Compile(class FMaterialCompiler* Compiler, int32 OutputIndex);
	UE_API virtual int32 CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex);

	UE_API bool IsUsingNewHLSLGenerator() const;

	/** Parameters that control how the MIR builder builds this expression and treats its inputs. */
	struct FBuildParams
	{
		/**
		 * When true, the MIR builder does not pre-build the expression's inputs before calling Build().
		 * The expression instead requests only the inputs it actually needs on demand from within Build(),
		 * deferring via UE_MIR_CHECK until they are ready. Expressions that conditionally consume their
		 * inputs (switches, function calls) set this to avoid building inputs that would go unused.
		 */
		bool bOnDemandInputRequest = false;

		/**
		 * When true, some inputs are pins of single material attributes (Make MaterialAttributes, and Set MaterialAttributes
		 * after its first input). In compatibility mode, splitting per attribute a MaterialAttributes value read as a
		 * primitive stops at this expression, whichever of its inputs the read comes through.
		 */
		bool bHasAttributePins = false;

		/**
		 * The number of leading inputs that read a MaterialAttributes value as a primitive, whatever the expression
		 * outputs. The If comparison operands (A, B) accept MaterialAttributes but compare them as primitives.
		 */
		uint8 NumPrimitiveOperandInputs = 0;

		/** Opt this expression into on-demand input resolution. */
		FBuildParams& EnableOnDemandInputRequest() { bOnDemandInputRequest = true; return *this; }

		/** Declare that some inputs are pins of single material attributes. */
		FBuildParams& EnableAttributePins() { bHasAttributePins = true; return *this; }

		/** Make the first InNumInputs inputs read MaterialAttributes values as primitives. */
		FBuildParams& SetNumPrimitiveOperandInputs(uint8 InNumInputs) { NumPrimitiveOperandInputs = InNumInputs; return *this; }
	};

	/** Returns the parameters that control how the MIR builder builds this expression and treats its inputs. */
	UE_API virtual FBuildParams GetBuildParams() const;

	/**
	 * Builds this expression's material IR.
	 * 
	 * This function is responsible for doing the semantic analysis on this error, error checking and reporting and
	 * implementing this expression's logic by emitting appropriate material IR values.
	 */
	UE_API virtual void Build(FMaterialEmitter& Emitter);

	/* Material expressions can add shader tags that to a material.  Adding a shader tag helps to identify materials
	 *  that use certain material expressions, and can be used to limit shader generation to only materials that have
	 *  use that material expression
	 */
	virtual void GetShaderTags(TArray<FName>& ShaderTagsOut) {}

	/**
	* Returns whether the creation of this expression is allowed in a given material or material function
	*
	* @param MaterialOrFunction - The material or function for this expression to test against
	* @return True if this expression can be created in this material or function, false otherwise.
	*/
	UE_API virtual bool IsAllowedIn(const UObject* MaterialOrFunction) const;


	/**
	 * Textures whose PostEditChange should force materials referencing this expression to
	 * recompile immediately.
	 */
	virtual void GetTexturesForceMaterialRecompile(TArray<UTexture *> &Textures) const { }

	/**
	 * Contribution to the material's shadermap DDC key from this expression's texture dependencies.
	 * Returns a hash of ONLY the texture dependent state that would produce different Shader/ShaderMap output.
	 */
	virtual uint64 GetTexturesForceMaterialRecompileHash() const { return 0; }

	/** An asset or layer stack a material's pending shader cache attempt depends on through this expression; all null when none. */
	struct FCacheAttemptDependency
	{
		/** The function this expression calls. */
		UMaterialFunctionInterface* Function = nullptr;

		/** The parameter collection this expression reads. */
		UMaterialParameterCollection* Collection = nullptr;

		/** The layers of a material layers expression, which a material instance's static layer parameters can replace. */
		const FMaterialLayersFunctionsRuntimeData* DefaultLayers = nullptr;
	};

	/** Returns what a material's pending shader cache attempt depends on through this expression, so editing it rejects the attempt. */
	virtual FCacheAttemptDependency GetCacheAttemptDependency() const { return {}; }

	/** 
	 * To get any texture references this expression emits.
	 * This is used to link the compiled uniform expressions with their default texture values. 
	 * Any UMaterialExpression whose compilation creates a texture uniform expression (eg Compiler->Texture, Compiler->TextureParameter) must implement this.
	 */
	virtual UObject* GetReferencedTexture() const { return nullptr; }

	using ReferencedTextureArray = TArray<UObject*, TInlineAllocator<4>>; 
	virtual ReferencedTextureArray GetReferencedTextures() const { return { GetReferencedTexture() }; }
	
	/** Returns true if GetReferencedTexture() / GetReferencedTextures() can ever return a valid pointer(s). */
	virtual bool CanReferenceTexture() const { return false; }

	virtual UTextureCollection* GetReferencedTextureCollection() const { return nullptr; }

	/** Counts the number of inputs this expression has. Default implementation has O(n) complexity. */
	UE_API virtual int32 CountInputs() const;

	/**
	 * Returns the output at specified index is valid
	 */
	FExpressionOutput* GetOutput(int32 OutputIndex) { return Outputs.IsValidIndex(OutputIndex) ? &Outputs[OutputIndex] : nullptr; }

	/**
	 * Returns the input at index InputIndex if valid, nullptr otherwise.
	 * Note: Implementations are required to return nullptr for invalid input indices.
	 */
	UE_API virtual FExpressionInput* GetInput(int32 InputIndex);
	const FExpressionInput* GetInput(int32 InputIndex) const { return const_cast<UMaterialExpression*>(this)->GetInput(InputIndex); }

	UE_DEPRECATED(5.5, "Use FExpressionInputIterator instead or GetInput() directly.")
	UE_API virtual TArrayView<FExpressionInput*> GetInputsView();

	UE_API virtual FName GetInputName(int32 InputIndex) const;
	
	UE_API virtual bool IsInputConnectionRequired(int32 InputIndex) const;
		
	UE_DEPRECATED(5.6, "Use EMaterialValueType GetInputValueType(...) instead")
	UE_API virtual uint32 GetInputType(int32 InputIndex);

	UE_API virtual TArray<FExpressionOutput>& GetOutputs();

	UE_DEPRECATED(5.6, "Use EMaterialValueType GetOutputValueType(...) instead")
	UE_API virtual uint32 GetOutputType(int32 OutputIndex);
	
	virtual EMaterialValueType GetInputValueType(int32 InputIndex)
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return static_cast<EMaterialValueType>(GetInputType(InputIndex));
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
	
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex)
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return static_cast<EMaterialValueType>(GetOutputType(OutputIndex));
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	virtual bool IsStaticExpression() const { return false; }
	virtual bool CanUserDeleteExpression() const { return true; }

	UE_API virtual FText GetCreationDescription() const;
	UE_API virtual FText GetCreationName() const;

	/**
	 *	Get the width required by this expression (in the material editor).
	 *
	 *	@return	int32			The width in pixels.
	 */
	UE_API virtual int32 GetWidth() const;
	UE_API virtual bool UsesLeftGutter() const;
	UE_API virtual bool UsesRightGutter() const;

	/**
	 *	Returns the text to display on the material expression (in the material editor).
	 *
	 *	@return	FString		The text to display.
	 */
	UE_API virtual void GetCaption(TArray<FString>& OutCaptions) const;
	/** Get a single line description of the material expression (used for lists) */
	UE_API virtual FString GetDescription() const;
	/** Get a tooltip for the specified connector. */
	UE_API virtual void GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip);

	/** Get a tooltip for the expression itself. */
	UE_API virtual void GetExpressionToolTip(TArray<FString>& OutToolTip);

	/** A warning about the current CVar configuration to show on the expression's node in the material editor, empty if none */
	UE_API virtual FText GetConfigurationWarning() const;
	/**
	 *	Returns the amount of padding to use for the label.
	 *
	 *	@return int32			The padding (in pixels).
	 */
	virtual int GetLabelPadding() { return 0; }
#endif // WITH_EDITOR

	/**
	 * @return whether the expression preview needs realtime update
	 */
#if WITH_EDITOR
	virtual bool NeedsRealtimePreview() { return false; }

	/**
	 * @return text overlaid over the preview in the material editor
	 */
	virtual FText GetPreviewOverlayText() const { return FText(); }

	/**
	 * MatchesSearchQuery: Check this expression to see if it matches the search query
	 * @param SearchQuery - User's search query (never blank)
	 * @return true if the expression matches the search query
	 */
	UE_API virtual bool MatchesSearchQuery( const TCHAR* SearchQuery );

	/**
	 * Check this expression and, if applicable, its sub-objects, to see if it matches the search query.
	 * @param SearchQuery - User's search query (never blank)
	 * @param bInOutEmbeddedViaNode - Accumulator flag: set to true by function-call expressions when the match comes
	 *        from an embedded sub-graph node. The base implementation leaves it unchanged; callers initialize it.
	 * @return true if the expression matches the search query
	 */
	UE_API virtual bool DeepSearchQuery(const TCHAR* SearchQuery, bool& bInOutEmbeddedViaNode);

	/**
	 * Marks certain expression types as outputting material attributes. Allows the material editor preview material to know if it should use its material attributes pin.
	 */
	virtual bool IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) { return false; }

	UE_DEPRECATED(6.0, "Use IsResultMaterialAttributes(OutputIndex, RecursionGuard); the guarded overload detects input cycles.")
	bool IsResultMaterialAttributes(int32 OutputIndex) { return IsResultMaterialAttributes(OutputIndex, {}); }

	/**
	 * Marks certain expression types as outputting Substrate material. Allows the material functions to directly return a Substrate material as output pin.
	 */
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) { return false; }

	UE_DEPRECATED(6.0, "Use IsResultSubstrateMaterial(OutputIndex, RecursionGuard); the guarded overload detects input cycles.")
	bool IsResultSubstrateMaterial(int32 OutputIndex) { return IsResultSubstrateMaterial(OutputIndex, {}); }

	/**
	 * Returns specific EMaterialValueType when the result is MaterialAttributes or Substrate Material, MCT_Unknown otherwise
	 */
	UE_API EMaterialValueType GetCompositeOutput(int32 OutputIndex);

	/**
	 * Recursively parse nodes outputing Substrate material in order to gather all the possible shading models used in a material graph output a Substrate material.
	 */
	UE_API virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex);

	UE_DEPRECATED(5.8, "Please use SubstrateGenerateMaterialTopologyTree taking the FSubstrateTranslatorDataInterface parameter.")
	UE_API virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(class FMaterialCompiler* Compiler, class UMaterialExpression* Parent, int32 OutputIndex);

	/**
	 * A Substrate material is a tree with FrontMaterial being its root and BSDF being leaves, with operators in the middle.
	 * This recursively parse nodes outputing Substrate material in order to gather the maximum distance to any leaves.
	 * This is used to drive the bottom up order processing of those nodes. 
	 */
	UE_API virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex);

	/**
	 * If true, discards the output index when caching this expression which allows more cases to re-use the output instead of adding a separate instruction
	 */
	virtual bool CanIgnoreOutputIndex() { return false; }
#endif // WITH_EDITOR

#if WITH_EDITOR
	/**
	 * Check if input exppresion is directly connected to the material.
	 */
	UE_API virtual bool IsExpressionConnected(FExpressionInput* Input, int32 OutputIndex);

	/**
	 * Connects the specified input expression to the specified output of this expression.
	 */
	UE_API virtual void ConnectExpression(FExpressionInput* Input, int32 OutputIndex);
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
	/** 
	* Generates a GUID for the parameter expression if one doesn't already exist and we are one.
	*
	* @param bForceGeneration	Whether we should generate a GUID even if it is already valid.
	*/
	UE_API void UpdateParameterGuid(bool bForceGeneration, bool bAllowMarkingPackageDirty);

	/** Callback to access derived classes' parameter expression id. */
	UE_API virtual FGuid& GetParameterExpressionId();

	/**
	* Generates a GUID for this expression if one doesn't already exist.
	*
	* @param bForceGeneration	Whether we should generate a GUID even if it is already valid.
	*/
	UE_API void UpdateMaterialExpressionGuid(bool bForceGeneration, bool bAllowMarkingPackageDirty);
	
	/** Return the material expression guid. */
	virtual FGuid& GetMaterialExpressionId()
	{
		return MaterialExpressionGuid;
	}

	/** Asserts if the expression is not contained by its Material or Function's expressions array. */
	UE_API void ValidateState();
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

	/** Returns whether or not this expression should show the preview widget */
	UE_API bool ShouldShowPreview() const;

	/** Returns the keywords that should be used when searching for this expression */
	virtual FText GetKeywords() const {return FText::GetEmpty();}

	/**
	 * Recursively gets a list of all expressions that are connected to this
	 * Checks for repeats so that it can't end up in an infinite loop
	 *
	 * @param InputExpressions Array to contain/pass on expressions
	 *
	 * @return Whether a repeat was found while getting expressions
	 */
	UE_API bool GetAllInputExpressions(TArray<UMaterialExpression*>& InputExpressions);

	/**
	 * Can this node be renamed?
	 */
	UE_API virtual bool CanRenameNode() const;

	/**
	 * Returns the current 'name' of the node (typically a parameter name).
	 * Only valid to call on a node that previously returned CanRenameNode() = true.
	 */
	UE_API virtual FString GetEditableName() const;

	/**
	 * Sets the current 'name' of the node (typically a parameter name)
	 * Only valid to call on a node that previously returned CanRenameNode() = true.
	 */
	UE_API virtual void SetEditableName(const FString& NewName);

	/** 
	* Parameter Name functions, this is requires as multiple class have ParameterName
	* but are not UMaterialExpressionParameter due to class hierarchy. */
	virtual bool HasAParameterName() const { return false; }
	UE_API virtual void ValidateParameterName(const bool bAllowDuplicateName = true);
	UE_API virtual bool HasClassAndNameCollision(UMaterialExpression* OtherExpression) const;

	UE_API EMaterialParameterType GetParameterType() const;

	virtual FName GetParameterName() const { return NAME_None; }
	virtual void SetParameterName(const FName& Name) {}
	virtual bool GetParameterValue(FMaterialParameterMetadata& OutMeta) const { return false; }
	virtual bool SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags = EMaterialExpressionSetParameterValueFlags::None) { return false; }

	/**
	 * Gets the material parameters held inside the expression, e.g. the parameters of a UMSL expression. A parameter
	 * expression reports its own single parameter with GetParameterName and GetParameterValue instead. The material
	 * collects these with its other parameters, and changes them with SetParameterValue.
	 */
	virtual void GetInnerParameters(TArray<TPair<FName, FMaterialParameterMetadata>>& OutParameters) const {}

	/**
	 * Gets the parameter held inside the expression whose GUID is Guid (see GetInnerParameters): its name and its
	 * metadata, each if not null. Returns false if the expression holds none. An expression holding parameters overrides it
	 * to find one without making the metadata of all, e.g. for GUID lookups.
	 */
	UE_API virtual bool GetInnerParameter(const FGuid& Guid, FName* OutName, FMaterialParameterMetadata* OutMeta) const;

	/**
	 * Gets expressions equivalent to what the expression uses that its material must know before it is translated, besides
	 * what its class and its connected inputs tell, e.g. a Set Material Attributes expression setting the attributes the
	 * code it holds sets. The material analyzes them like the expressions of its graph (see FMaterialCachedExpressionData).
	 * They aren't in the graph and aren't parameter expressions: the expression reports its parameters itself.
	 */
	virtual TConstArrayView<TObjectPtr<UMaterialExpression>> GetEquivalentExpressions() const { return {}; }

	virtual void GetLandscapeLayerNames(TArray<FName>& OutLayers) const {}
	virtual void GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const {}

	/**
	 * Adds to the material's cached expression data what the expression's class tells about the material, e.g. that it
	 * has a given output, after the analysis has added the expression's parameters and textures. An expression that uses
	 * material functions or layers analyzes their expressions through Analysis.
	 */
	UE_API virtual void AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis);

	/**
	 * Called after a node copy, once the Material and Function properties are set correctly and that all new expressions are added to Material->Expressions
	 * @param	CopiedExpressions	The expressions copied in this copy
	 */
	virtual void PostCopyNode(const TArray<UMaterialExpression*>& CopiedExpressions) {}

	/** 
	 * Checks if a pin of specified PinDirection and PinIndex can be deleted 
	 * @param PinDirection direction of the pin
	 * @param PinIndex index of the pin 
	 * @return returns true if the pin can be deleted
	 */
	virtual bool CanDeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex) const { return false; }

	/**
	 * Deletes the pin of specified PinDirection and PinIndex. Should only be used if CanDeletePin returns true for that pin
	 * @param PinDirection direction of the pin
	 * @param PinIndex index of the pin
	 */
	virtual void DeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex) {}

	/**
	 * Allows Material Expressions to register additional actions in the context menu
	 * @param ActionMenuBuilder action menu builder to add actions to
	 * @param CategoryName category name for actions
	 */
	virtual void RegisterAdditionalMenuActions(FGraphActionMenuBuilder& ActionMenuBuilder, const FText& CategoryName) {}

protected:
	/** Caches the list of fixed expression inputs this expression has. */
	TArray<FExpressionInput*> CachedInputs;
#endif // WITH_EDITOR
};

/** Specifies what reference point should be used */
UENUM(ScriptPackage=Engine)
enum class EPositionOrigin : uint8
{
	/** Absolute world position, i.e. relative to (0,0,0) */
	Absolute UMETA(DisplayName="Absolute World Position"),

	/** Camera relative world position, i.e. translated world space */
	CameraRelative UMETA(DisplayName="Camera Relative World Position")
};


#if WITH_EDITOR

/**
 * @brief An iterator for traversing the inputs of a UMaterialExpression.
 *
 * This struct provides a way to iterate over the inputs of a given
 * UMaterialExpression. It starts from the first input and advances
 * through subsequent inputs until all are iterated through.
 *
 * Usage:
 *
 * @code
 * UMaterialExpression* MyExpression = ...;
 * for (FExpressionInputIterator It{ MyExpression }; It; ++It)
 * {
 *     // Process the input, e.g. It->Input->IsConnected();
 * }
 * @endcode
 */
struct FExpressionInputIterator
{
	/** The expression whose inputs to iterate through. */
    UMaterialExpression* Expression;

	/** Current input. */
    FExpressionInput* Input;

	/** Current input index. */
	int Index;

    FExpressionInputIterator(UMaterialExpression* InExpression)
    : Expression{ InExpression }
    , Input{ InExpression ? InExpression->GetInput(0) : nullptr }
    , Index{ 0 }
    {
    }

    operator bool() const
    {
        return Input != nullptr;
    }

    FExpressionInputIterator& operator++()
    {
		Index += 1;
		Input = Expression->GetInput(Index);
        return *this;
    }

    FExpressionInput* operator->()
    {
        return Input;
    }
};

/**
* @brief An iterator for traversing the outputs of a UMaterialExpression.
*
* This struct provides a way to iterate over the outputs of a given
* UMaterialExpression. It starts from the first output and advances
* through subsequent outputs until all are iterated through.
*
* Usage:
*
* @code
* UMaterialExpression* MyExpression = ...;
* for (FExpressionOutputIterator It{ MyExpression }; It; ++It)
* {
*     // Process the output, e.g. It->Output->IsConnected();
* }
* @endcode
*/
struct FExpressionOutputIterator
{
	/** The expression whose outputs to iterate through. */
    UMaterialExpression* Expression;

	/** Current output. */
    FExpressionOutput* Output;

	/** Current output index. */
	int Index;

    FExpressionOutputIterator(UMaterialExpression* InExpression)
    : Expression{ InExpression }
    , Output{ InExpression->GetOutput(0) }
    , Index{ 0 }
    {
    }

    operator bool() const
    {
        return Output != nullptr;
    }

    FExpressionOutputIterator& operator++()
    {
		Index += 1;
		Output = Expression->GetOutput(Index);
        return *this;
    }

    FExpressionOutput* operator->()
    {
        return Output;
    }
};

#endif // WITH_EDITOR

/** Parses a string into multiple lines, for use with tooltips. */
extern UE_API void ConvertToMultilineToolTip(const FString& InToolTip, const int32 TargetLineLength, TArray<FString>& OutToolTip);

/** Given a combination of EMaterialValueType flags, get text descriptions of all types */
UE_DEPRECATED(5.8, "Use the GetMaterialValueTypeDescriptions(EMaterialValueType...) overload instead")
extern UE_API void GetMaterialValueTypeDescriptions(const uint32 MaterialValueType, TArray<FText>& OutDescriptions);
extern UE_API void GetMaterialValueTypeDescriptions(const EMaterialValueType MaterialValueType, TArray<FText>& OutDescriptions);

/** Check whether a combination of EMaterialValueType flags can be connected */
UE_DEPRECATED(5.8, "Use the CanConnectMaterialValueTypes(EMaterialValueType, EMaterialValueType) overload instead")
extern UE_API bool CanConnectMaterialValueTypes(const uint32 InputType, const uint32 OutputType);
extern UE_API bool CanConnectMaterialValueTypes(const EMaterialValueType InputType, const EMaterialValueType OutputType);

#if WITH_EDITOR
namespace UE::Materials
{
/** Calls Object's PostEditChangeProperty as the editor does when it changes the property named Name. */
UE_API void SendPostEditChangeProperty(UObject* Object, const FName& Name);

/** Whether two outputs are the same, including the case of their names, which the editor displays. */
UE_API bool IsSameExpressionOutput(const FExpressionOutput& A, const FExpressionOutput& B);

/** The value type of what Input connects to, seen through reroutes: material attributes, Substrate data or the output's own type. */
UE_API EMaterialValueType GetRealInputValueType(const FExpressionInput& Input);
}
#endif // WITH_EDITOR

#undef UE_API
