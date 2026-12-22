// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "MIR/MIRValues.h"
#include "MIR/MIRUniforms.h"
#include "MIR/MIRUserData.h"
#include "Math/NumericLimits.h"
#include "Misc/Crc.h"
#include "Misc/MemStack.h"

#if WITH_EDITOR

#define UE_API MATERIALBUILD_API

namespace MIR {

// The most entry points a module can have: the analysis tracks them in 64 bit masks.
inline constexpr int32 MaxEntryPoints = 64;

// The frontend a module is built for, given to the emitter and the analysis. MIR doesn't know what the module is built
// from: the frontend tracks that, records the errors MIR hands it and decides how things are named. Every method is pure
// virtual so that each frontend, including the forwarding FFrontendOverrideScope, handles new ones.
struct IFrontend
{
	virtual ~IFrontend() = default;

	// Returns the text of an error found while emitting, before it is reported or, in the compatibility mode, deferred to
	// the analysis. Sources are the frontend tags of the values the error is about.
	virtual FString FormatError(FStringView Message, TConstArrayView<const void*> Sources) = 0;

	// How errors name the source a frontend tag refers to, e.g. "input 'A'". Empty if unnamed.
	virtual FString GetSourceName(const void* Source) const = 0;

	// Value is the value the analysis found the error on, null for errors reported while emitting or about no value.
	// ReportIndex orders errors by emission, MAX_uint32 sorting last.
	virtual void ReportError(FStringView Message, const FValue* Value, uint32 ReportIndex) = 0;

	// Returns the display name of the given uniform, empty if unknown.
	virtual FString GetUniformName(const FValue* Uniform) const = 0;

	// Value was emitted, new or reused.
	virtual void OnValueEmitted(const FValue* Value) = 0;

	// Operator() returned the splat wrapper VectorResult around the scalar operator ScalarResult that does the work: it may
	// rewrite Op(A, B) over splat operands into Cast(Op(A[0], B[0])).
	virtual void OnOperatorScalarized(const FValue* VectorResult, const FValue* ScalarResult) = 0;
};

// A frontend that drops errors and names nothing, e.g. for tests. Override what to record.
struct FNullFrontend : IFrontend
{
	virtual FString FormatError(FStringView Message, TConstArrayView<const void*> Sources) override { return FString(Message); }
	virtual FString GetSourceName(const void* Source) const override { return {}; }
	virtual void ReportError(FStringView Message, const FValue* Value, uint32 ReportIndex) override {}
	virtual FString GetUniformName(const FValue* Uniform) const override { return {}; }
	virtual void OnValueEmitted(const FValue* Value) override {}
	virtual void OnOperatorScalarized(const FValue* VectorResult, const FValue* ScalarResult) override {}
};

// This class represents the intermediate representation (IR) built by a frontend from its source graph.
// The module holds the IR value graph organized in entry points, and sidecar user data frontends attach to it. The IR
// graph must be translated into a target backend such as HLSL or specific Preshader opcodes for execution.
class FModule
{
public:
	// An entry point is a sequence of instructions that evaluates a set of "output" instructions.
	// A way to think of an entry point is as the "main scope" or the "body" of a C function.
	// Each shader stage (Vertex, Pixel and Compute) gets its own entry point with one or more outputs.
	// Other entry points are crated by user specified "local functions", such as custom outputs.
	struct FEntryPoint
	{
		// This entry point's user name.
		FStringView Name;
		
		// The shader stage this entry point is intended to run in.
		MIR::EStage Stage;
		
		// The root block containing this entry point's instructions.
		MIR::FBlock RootBlock;

		// An array of terminal values this entry point evaluates.
		TArray<MIR::FInstruction*> Outputs;

		// The uniform table of the uniforms this entry point reads.
		FUniformTableId UniformTable{ 0 };

		// The graph function whose body this entry point holds, null for the entry point of a stage.
		MIR::FFunctionGraph const* Function = nullptr;
	};

	// Iterates the indices of the entry points the module analyzer analyzed, in index order, see GetAnalyzedEntryPoints().
	struct FAnalyzedEntryPoints
	{
		struct FIterator
		{
			uint64 Mask;

			int32 operator*() const { return static_cast<int32>(FMath::CountTrailingZeros64(Mask)); }
			FIterator& operator++() { Mask &= Mask - 1; return *this; }
			bool operator!=(FIterator const& InOther) const { return Mask != InOther.Mask; }
		};

		uint64 Mask;

		FIterator begin() const { return { Mask }; }
		FIterator end() const { return { 0 }; }
	};

public:
	UE_API FModule();
	UE_API ~FModule();

	// Clears the module, releasing all stored data.
	UE_API void Empty();

	// Use returned object to Make/Set and then later Get user data that needs bound to a module and with
	// the same lifetime of this module.
	// This mechanism is useful to declare feature-specific sidecar data that you can for instance read/write
	// in support of custom Extern instructions when implementing a new feature. These side effects can be after
	// translation further manipulated to complete your feature implementation.
	FUserData& UserData() { return MyUserData; }
	const FUserData& UserData() const { return MyUserData; }

	// Adds a new entry point with specified name, stage and optionally the expected number of evaluated output values hint.
	UE_API int32 AddEntryPoint(FStringView Name, MIR::EStage Stage, int32 NumOutputsHint = 0);

	// Returns the number of procedures inthe module.
	int32 GetNumEntryPoints() const { return EntryPoints.Num(); }

	// Gets the entry point of given Index previously added with AddEntryPoint().
	FEntryPoint& GetEntryPoint(int32 Index) { return EntryPoints[Index]; }
	const FEntryPoint& GetEntryPoint(int32 Index) const { return EntryPoints[Index]; }

	// Returns whether the module analyzer analyzed the entry point. Only an analyzed entry point has its instructions
	// linked into its root block and its per-entry-point storage allocated. The analyzer skips the body of a graph function nothing calls.
	bool IsEntryPointAnalyzed(int32 InIndex) const { return InIndex >= 0 && InIndex < MaxEntryPoints && (AnalyzedEntryPointsMask & (1ull << InIndex)) != 0; }

	// Returns the indices of the entry points the module analyzer analyzed, see IsEntryPointAnalyzed(). Code reading the
	// per-entry-point storage of instructions iterates these rather than every entry point.
	FAnalyzedEntryPoints GetAnalyzedEntryPoints() const { return { AnalyzedEntryPointsMask }; }

	// Adds a value to the module's list of all values, and sets its ModuleIndex.
	void AddValue(MIR::FValue* Value)
	{
		Value->ModuleIndex = (uint32)Values.Num();
		Values.Add(Value);
	}

	// Returns all the values in the module, in emission order.
	TConstArrayView<MIR::FValue*> GetValues() const { return Values; }

	// Adds an HLSL function in the module.
	UE_API void AddFunctionHLSL(const MIR::FFunctionHLSL* Function);

	// Returns the array of HLSL-defined user-functions in the module.
	TConstArrayView<const MIR::FFunctionHLSL*> GetFunctionHLSLs() const { return FunctionHLSLs; };

	// Registers a graph-bodied user-function in the module. Called by FEmitter::BeginFunctionGraph.
	void AddFunctionGraph(MIR::FFunctionGraph const* InFunction);

	// Returns the graph-bodied user-functions in the module, in declaration order.
	TConstArrayView<MIR::FFunctionGraph const*> GetFunctionGraphs() const { return FunctionGraphs; }

	// Returns the next module-unique user-function id. Shared by HLSL and graph functions so their "C<Id>_<Name>" identifiers never collide.
	uint16 AllocateFunctionUniqueId();

	// Stores a user-defined string and returns a view of it.
	UE_API FStringView InternString(FStringView InString);

	// Returns the tuple type with the given element types, recording it if this is the first request. Equal element lists
	// return the same descriptor, so tuple types compare by address. Elements must be storable and not column vectors.
	UE_API const FTupleType* FindOrAddTupleType(TConstArrayView<FType> Elements);

	// Adds a uniform table, which entry points read their uniforms.
	UE_API FUniformTableId AddUniformTable(const FUniformTableSettings& Settings);

	// Returns the number of uniform tables in the module.
	int32 GetNumUniformTables() const { return UniformTables.Num(); }

	// A table lists its live uniforms and where they are allocated once the module is analyzed.
	const FUniformTable& GetUniformTable(FUniformTableId Table) const { return UniformTables[Table.Index]; }
	void SetUniformTable(FUniformTableId Table, FUniformTable InUniformTable) { UniformTables[Table.Index] = MoveTemp(InUniformTable); }

	// Returns a live uniform of an analyzed module.
	const FPrimitiveUniform& GetUniform(FPrimitiveUniformId Uniform) const { return UniformTables[Uniform.Table.Index].Primitives[Uniform.Index]; }
	const FTextureUniform& GetUniform(FTextureUniformId Uniform) const { return UniformTables[Uniform.Table.Index].Textures[Uniform.Index]; }

	// Returns the internal memory allocator backing all module-owned allocations.
	FMemStackBase& GetAllocator() { return Allocator; }

private:
	// The module analyzer is the only one marking entry points analyzed.
	friend Internal::FModuleAnalyzer;

	// Marks the entry point as analyzed. Called by the module analyzer, which supports up to MaxEntryPoints entry points.
	void MarkEntryPointAnalyzed(int32 InIndex)
	{
		check(InIndex >= 0 && InIndex < MaxEntryPoints);
		AnalyzedEntryPointsMask |= 1ull << InIndex;
	}

	// The chunk allocator used to contain child allocations (e.g., values, interned strings, etc)
	FMemStackBase Allocator;

	// Sidecar storage for feature-specific data attached to this module (see GetUserData()).
	FUserData MyUserData;

	// Array of all the IR values contained in this module.
	TArray<MIR::FValue*> Values;

	// Array of entry points in this module.
	TArray<FEntryPoint> EntryPoints;

	// One bit per entry point the module analyzer analyzed, see IsEntryPointAnalyzed().
	uint64 AnalyzedEntryPointsMask = 0;

	// Case-sensitive: HLSL names and string constants differing only by case are different strings.
	struct FInternedStringKeyFuncs : DefaultKeyFuncs<FStringView>
	{
		static bool Matches(FStringView A, FStringView B)
		{
			return A.Equals(B, ESearchCase::CaseSensitive);
		}

		static uint32 GetKeyHash(FStringView Key)
		{
			return FCrc::MemCrc32(Key.GetData(), static_cast<int32>(Key.NumBytes()));
		}
	};

	// Stores the set of user generated interned strings in this module.
	TSet<FStringView, FInternedStringKeyFuncs> InternedStrings;

	// Matches tuple descriptors by their element types.
	struct FTupleTypeKeyFuncs : BaseKeyFuncs<const FTupleType*, TConstArrayView<FType>>
	{
		UE_API static TConstArrayView<FType> GetSetKey(const FTupleType* TupleType);
		UE_API static bool Matches(TConstArrayView<FType> A, TConstArrayView<FType> B);
		UE_API static uint32 GetKeyHash(TConstArrayView<FType> Key);
	};

	// The tuple types recorded in this module (see FindOrAddTupleType).
	TSet<const FTupleType*, FTupleTypeKeyFuncs> TupleTypes;

	// Array of HLSL-defined user-functions in the module.
	TArray<const MIR::FFunctionHLSL*> FunctionHLSLs;

	// Array of graph-bodied user-functions in the module, in declaration order.
	TArray<MIR::FFunctionGraph const*> FunctionGraphs;

	// Number of user-function ids handed out so far, see AllocateFunctionUniqueId().
	uint16 NumAllocatedFunctionIds = 0;

	// Array of uniform tables in this module.
	TArray<FUniformTable> UniformTables;
};

} // namespace MIR

#undef UE_API

#endif // #if WITH_EDITOR
