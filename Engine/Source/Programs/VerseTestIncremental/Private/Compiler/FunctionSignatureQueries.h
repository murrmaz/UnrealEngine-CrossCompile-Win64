// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Compiler/BuiltInQueries.h"
#include "Compiler/DeclarationQueries.h"
#include "Compiler/DefinitionTypeQueries.h"
#include "Compiler/DesugarQueries.h"
#include "Compiler/EffectSet.h"
#include "Compiler/TypeExpressionQueries.h"
#include "Compiler/TypeQueries.h"
#include "NessCtti.h"
#include "QueryEngine/OffsetPtr.h"
#include "QueryEngine/QueryContext.h"

#include "Containers/Array.h"
#include "HAL/Platform.h"

#include "uLang/Common/Text/UTF8String.h"

// LSA: Legacy/SemanticAnalyzer/LegacySemanticAnalyzer.cpp

enum class EFunctionSignatureKind : uint8
{
	// A form that is not analyzed yet, or a function whose signature is an error
	NotHandled,

	// Not handled: a function with no return type whose body is a type expression or an archetype, and that may be used in
	// what its body's analysis runs (MayBeUsedInBody)
	UsedInBody,

	HasSignature,

	// Not handled: a function with no return type whose body is no class. Its parameters are analyzed. Its return types are
	// what the type of its body flows into, which FunctionBodyQuery analyzes.
	NoReturnType,

	// Not handled: a function with no return type whose types are made of themselves, and that the types of other
	// definitions alone use. Each such use is reported and is of the unknown type. Its parameters are analyzed.
	MadeOfItself,
};
NESS_REFLECT_ENUM(, EFunctionSignatureKind, NotHandled, UsedInBody, HasSignature, NoReturnType, MadeOfItself);

// A data definition of a function that is a parameter of it
struct FFunctionParam
{
	static constexpr bool bUsesPackedSerializer = true;

	// One with no name, and an explicit type parameter, has a generated name
	FOffsetString Name;

	// As _NegativeType and GetType. Not the named type a `?Name` parameter is in the function's type.
	TQueryHandle<FType> NegativeType;
	TQueryHandle<FType> PositiveType;

	// As _bNamed: `?Name`
	bool bNamed = false;

	// As GetAstNode: the parameter's definition. Null of a parameter with no name.
	SAstNodeRef Node;

	// Of an explicit type parameter (`t:type`): the type variable that uses of it are (_ImplicitParam)
	TQueryHandle<FTypeVariableType> ImplicitParam;
};
NESS_REFLECT_STRUCT(, FFunctionParam, void, Name, NegativeType, PositiveType, bNamed, Node, ImplicitParam);

// The default of a parameter of a parameter that is a function, `F(G(?X:int = 1):int)`
struct FInnerParamDefault
{
	static constexpr bool bUsesPackedSerializer = true;

	// The definition with the default
	SAstNodeRef Node;

	// The types the default is to have: those of the definition, with no name on them
	TQueryHandle<FType> NegativeType;
	TQueryHandle<FType> PositiveType;
};
NESS_REFLECT_STRUCT(, FInnerParamDefault, void, Node, NegativeType, PositiveType);

// The signature of a function, as CFunction of the legacy compiler has it
struct FFunctionSignature
{
	static constexpr bool bUsesPackedSerializer = true;

	EFunctionSignatureKind Kind = EFunctionSignatureKind::NotHandled;

	// As _NegativeType and _Signature.GetFunctionType(). Null unless HasSignature.
	TQueryHandle<FFunctionType> NegativeType;
	TQueryHandle<FFunctionType> PositiveType;

	// As _Signature.GetParams(): the data definitions of the function, in the order they are made. Of NoReturnType too.
	TOffsetArray<FFunctionParam> Params;

	// The defaults of the parameters of the function's parameters, in the order they are analyzed. Of NoReturnType too.
	TOffsetArray<FInnerParamDefault> InnerDefaults;

	// As _Signature.GetEffects(). Of NoReturnType too.
	FEffectSet Effects;

	// ExtensionMethod of `(Lhs).Name(Rhs)`
	EExtensionFieldAccessorKind ExtensionFieldAccessorKind = EExtensionFieldAccessorKind::Function;

	// Its body is the class of a parametric type (_bIsParametricTypeScope)
	bool bParametricTypeScope = false;

	// As CScope::_NextUniqueSymbolId of the function once its parameters are made
	uint64 NextUniqueSymbolId = 0;

	// Whether the parameters and the effects are analyzed
	bool HasParams() const { return Kind == EFunctionSignatureKind::HasSignature || Kind == EFunctionSignatureKind::NoReturnType || Kind == EFunctionSignatureKind::MadeOfItself; }
};
NESS_REFLECT_STRUCT(, FFunctionSignature, void, Kind, NegativeType, PositiveType, Params, InnerDefaults, Effects, ExtensionFieldAccessorKind, bParametricTypeScope, NextUniqueSymbolId);

struct FFunctionSignatureWords
{
	static constexpr bool bUsesPackedSerializer = true;

	// Names of the classes of `<closed>` and `<constructor>`
	FOffsetString ClosedClass;
	FOffsetString ConstructorClass;

	// `type`
	FOffsetString TypeMacro;

	// `class`, `struct`, `interface`
	TOffsetArray<FOffsetString> ClassMacros;

	// What the name of a parameter with no name is made from
	FOffsetString UnnamedParameter;

	// The functions the legacy compiler calls with no identifier of their name (_OpNameCall, _OpNameQuery, _OpNameNegate)
	TOffsetArray<FOffsetString> ImplicitOperators;

	// What is around a field's name in the name of a function it may mean: `operator'.Name'`, `operator'array.Name'`, `operator'map.Name'`
	TOffsetArray<FOffsetString> FieldOperatorPrefixes;
	FOffsetString FieldOperatorSuffix;
};
NESS_REFLECT_STRUCT(, FFunctionSignatureWords, void, ClosedClass, ConstructorClass, TypeMacro, ClassMacros, UnnamedParameter, ImplicitOperators,
	FieldOperatorPrefixes, FieldOperatorSuffix);

// As bMarkedAsConstructor of AnalyzeFunctionDefinition (LSA:9815-9818): `constructor` among the attributes of the function's
// name, by its name
bool IsMarkedAsConstructor(IQueryContext& Context, const VerseInc::CExprIdentifierUnresolved& FunctionName);

// Whether Class, the definition of a class, struct or interface, is the body of a function marked `constructor` in that
// way. The legacy compiler makes no parametric type of such a function: its body is the body of a function, in which the
// class is a definition (ValidateConstructorFunctionBody).
bool IsConstructorFunctionBody(IQueryContext& Context, const FDefinition& Class);

// The body FunctionSignatureQuery reads the return type of Function from, as a type expression in the function's scope:
// of a function of a module with no return type that is not marked `constructor`, a body that is no macro that defines a
// type or a module. Null of any other. A query that calls it registers with AddFunctionSignatureAnalysis and
// AddTypeDeclarationWords.
const VerseInc::CExpressionBase* GetReturnTypeBody(IQueryContext& Context, const FDefinition& Function);

// Whether Function is a function with such a body that is written with no parameter. It has no type variable, so a use of
// it is of the one function wherever the use is. A query that calls it registers as for GetReturnTypeBody.
bool IsTypeFunctionWithNoParameter(IQueryContext& Context, const FDefinition& Function);

// The name of the archetype that is the body of Function, which FunctionSignatureQuery reads the return types of Function
// from as a type expression in the function's scope: of a function of a module marked `constructor` with no return type,
// whose body is a macro call of one clause that defines no type and no module. Null of any other. A query that calls it
// registers with AddFunctionSignatureAnalysis and AddTypeDeclarationWords.
const VerseInc::CExpressionBase* GetConstructedClassName(IQueryContext& Context, const FDefinition& Function);

// The archetype that is the body of Function where it is of a call, `c(int){..}`: FunctionSignatureQuery reads the return
// types of Function from its name and its first clause, type expressions in the function's scope. Of such a function whose
// body is a macro call of two clauses, the first no code block. Null of any other. A query that calls it registers as for
// GetConstructedClassName.
const VerseInc::CExprMacroCall* GetConstructedInstanceArchetype(IQueryContext& Context, const FDefinition& Function);

// The effects of a function definition, as AnalyzeFunctionDefinition reads them before anything else of the function
// (LSA:9815-9845)
struct FFunctionDefinitionEffects
{
	// As bMarkedAsConstructor (IsMarkedAsConstructor)
	bool bMarkedAsConstructor = false;

	// Not marked `constructor` and no return type: a function with the default effects of a parametric type
	bool bParametricType = false;

	// The effects of the function with no effect attribute, and those it has with the attributes of its invocation
	FEffectSet DefaultEffects;
	FEffectSet Effects;
};

// The effects of the function Definition defines in Scope. Invocation: its left side, whose callee is the function's name.
// What the attributes report is added to Glitches unless null.
FFunctionDefinitionEffects GetFunctionDefinitionEffects(IQueryContext& Context, const FScope& Scope, const FBuiltInTable& Table, const VerseInc::CExprDefinition& Definition,
	const VerseInc::CExprInvocation& Invocation, FGlitchList* Glitches);

// Adds the version and the data of AnalyzeFunctionSignature alone. A query that calls it registers with AddTypeExpressionAnalysis.
void AddFunctionSignatureAnalysis(FQueryRegistration& Registration);

// As AnalyzeFunctionDefinition of the legacy compiler and the type task it queues: the signature of the function Definition defines in Scope,
// a function declaration or the function of `type{_(:t):u}`. Its type variables are handles of the running query.
// Declaration: of a function declaration, null of the function of a `type{..}`.
// As GetFunctionBodyMacroName of the legacy compiler: the name of the class of a parametric type, "c(t)"
uLang::CUTF8String GetFunctionBodyMacroName(const uLang::CUTF8String& FunctionName, TConstArrayView<FFunctionParam> Params);

void AnalyzeFunctionSignature(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprDefinition& Definition, const TQueryHandle<FDefinition>& Declaration, FFunctionSignature& Result);

// What AnalyzeFunctionSignature knows of the function Definition defines in Scope when it has analyzed the parameters, as far
// as it handles them: OutState, which is not moved afterwards. False if the function and its definitions are not made.
bool MakeFunctionState(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprDefinition& Definition, FFunctionState& OutState);

// What the analysis of the signature of Function, a parametric type, knows of the function's type variables when it is done:
// each explicit type parameter is its type variable (CreateExplicitTypeVariables). From FunctionSignatureQuery's output, so
// that the variables are the handles the function's type has. False if the function is no parametric type a query handles.
bool MakeParametricTypeState(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Function, FFunctionState& OutState);

// The parameters and type variables of Function, whose body is no class of a parametric type, for its body: from
// FunctionSignatureQuery's output, of a function with no return type too (NoReturnType). False if not handled.
bool MakeBodyFunctionState(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Function, FFunctionState& OutState);

// The signature of Definition, a function declaration of a module of Project or a method of a class, struct or interface.
// A method of the class of a parametric type has the type variables of the function's own signature.
// So far one with a return type: parameters with and without a name, named ones, tuples of them, ones that are functions,
// explicit type parameters, the type variables of a `where`, an extension method, and its effects. And one with no return type
// whose body is a class, struct or interface: a parametric type. The type variables of the function are handles this query makes.
// The member is one handle, so the query runs again when the body changes. Its output changes with the body only of a function
// with no return type whose body is a type expression or an archetype, which its return types are read from. The signature of
// a parametric type reads no member of its class, struct, interface or union.
void FunctionSignatureQuery(IQueryContext& Context, TOutputHandle<FFunctionSignature> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Definition);

struct FBodyNameEdges
{
	static constexpr bool bUsesPackedSerializer = true;

	TOffsetArray<FOffsetString> Names;

	// Two of each name: where in Definitions those of the name end, then those of the functions a field of the name may mean
	TOffsetArray<int32> Ends;

	TOffsetArray<TQueryHandle<FDefinition>> Definitions;
};
NESS_REFLECT_STRUCT(, FBodyNameEdges, void, Names, Ends, Definitions);

// The names that the analysis of Definition reads, and for each the definitions of the name in the modules it may mean a
// member of. bTypeBody: Definition is come to from a body that is a type expression, where a class, struct, interface or
// union that is no parametric type is followed to its super types alone. bClassFunctions: and so is a function with no
// return type whose body is one. A module has no name.
void BodyNameEdgesQuery(IQueryContext& Context, TOutputHandle<FBodyNameEdges> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Definition, bool bTypeBody, bool bClassFunctions);

struct FFunctionUsedInBody
{
	static constexpr bool bUsesPackedSerializer = true;

	bool bMayBeUsed = false;
};
NESS_REFLECT_STRUCT(, FFunctionUsedInBody, void, bMayBeUsed);

// Whether a use of Function, whose own definition names it once, may be analyzed while its body is: one of the definitions
// that what the body names leads to names it. bNoParameter: a call of the name with an argument is of another function.
// bNoTypeVariable: Function has no type variable.
void FunctionUsedInBodyQuery(IQueryContext& Context, TOutputHandle<FFunctionUsedInBody> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Function,
	uLang::CUTF8String FunctionName, bool bTypeBody, bool bNoParameter, bool bNoTypeVariable);

// As CClass::AsNameCString: the name of Class, the definition of a class, struct or interface of Project, and of the class
// of a parametric type, whose definition is the function's, "c(t)". False of a parametric type whose signature is not handled.
bool GetClassName(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Class, uLang::CUTF8String& OutName);

// As ScopeAsType of the class of a parametric type: the positive class Function returns the type of, with the function's
// type variables as its arguments. Null if Function is no parametric type with a class whose signature is handled.
TQueryHandle<FType> GetParametricClassType(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Function);
