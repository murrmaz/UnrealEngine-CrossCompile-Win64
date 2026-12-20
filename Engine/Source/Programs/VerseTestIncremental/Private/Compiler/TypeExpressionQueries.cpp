// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Compiler/TypeExpressionQueries.h"

#include "Compiler/AccessLevelQueries.h"
#include "Compiler/Ast/Expression.h"
#include "Compiler/BuiltInQueries.h"
#include "Compiler/ConcreteQueries.h"
#include "Compiler/DataDefinitionQueries.h"
#include "Compiler/DeclarationQueries.h"
#include "Compiler/DefinitionMacroNameAnalysis.h"
#include "Compiler/DefinitionNameQueries.h"
#include "Compiler/DefinitionTypeQueries.h"
#include "Compiler/DefinitionUseChecks.h"
#include "Compiler/FunctionSignatureQueries.h"
#include "Compiler/IdentifierQueries.h"
#include "Compiler/Legacy/Parser/ReservedSymbols.h"
#include "Compiler/Legacy/SourceProject/UploadedAtFNVersion.h"
#include "Compiler/Legacy/SourceProject/VerseVersion.h"
#include "Compiler/SeveralDefinitionsAnalysis.h"
#include "Compiler/SpecifierQueries.h"
#include "Compiler/TypeApplicationAnalysis.h"
#include "Compiler/TypeDeclarationQueries.h"
#include "Compiler/TypePositionValueQueries.h"
#include "Compiler/TypeRelations.h"
#include "Compiler/TypeScopeQueries.h"
#include "Compiler/UnionQueries.h"
#include "Compiler/UnknownIdentifierAnalysis.h"
#include "Compiler/UsingQueries.h"
#include "Compiler/WhereAnalysis.h"
#include "QueryEngine/OffsetPtr.h"
#include "QueryEngine/QueryRegistry.h"

#include "Algo/Count.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Optional.h"
#include "Templates/UnrealTemplate.h"

#include "uLang/Common/Text/UTF8String.h"

#include <cmath>
#include <limits>

// LSA: Legacy/SemanticAnalyzer/LegacySemanticAnalyzer.cpp

// 1 - initial version
// 2 - an array type former
// 3 - a map type former
// 4 - every built-in type alias has a type
// 5 - an option type former and a call of `tuple`
// 6 - the type of a built-in type alias is its alias type
// 7 - an identifier that means a class, struct, interface, enum or type alias of the source
// 8 - function types `t->u` and `type{_(:t):u}`, `subtype(t)` and those with constraints, `generator(t)`, and the ranges `type{X:int where 0 <= X}`
// 9 - the effects of a function type are of the effect classes of the built-in table
// 10 - the function of `type{_(:t):u}` has the signature a function declaration has
// 11 - an instance of a parametric type, `c(int)`
// 12 - a use of a type variable of a `where` before its type constrains its bound. Not handled: a name of more than one definition,
//      an instance of a type parameter with constraints, and an argument that has `void` in it.
// 13 - a use of a definition whose type depends on the one being analyzed is of the unknown type; no walk of the source before a use
// 14 - the class of an instance of a parametric type has its name, as GetFunctionBodyMacroName
// 15 - names are looked up from the scope the expression is written in, and the version is of that scope's package
// 16 - a name used in a package with a compat constraint root is not handled
// 17 - a name in a function's signature is looked up from the function's scope, which has its parameters and type variables
// 18 - a name used in a scope that a `using` that is not handled adds to is not handled, and so is a call of a word of the
//      castable family where the name is not looked up
// 19 - an identifier with a qualifier or a context is what LookupIdentifier says; outputs the definition an identifier means
// 20 - an enumerator is no type; in a super type of a class no name closes a ring of types, also in a signature written there
// 21 - of a member of a class: from the class's scope, in the class of a parametric type with the function's type variables;
//      a name in it closes no ring of types
// 22 - TypeExpressionQuery does not handle an expression of a member of a class; a method as the callee of a call is not
//      handled, and its signature is not asked for
// 23 - TypeExpressionQuery handles an expression of a member of a class, struct or interface that is not the class of a
//      parametric type
// 24 - and of a member of the class of a parametric type, with the type variables of the function's signature
// 25 - what the analysis reports is the glitch list of the running query's output; effects that may not be used together make
//      the set the legacy compiler makes of them
// 26 - a literal and an enumerator are no type, which what reads them reports: a type former makes the unknown type of one.
//      A map type former with more than one key and a `type{..}` of more than one expression, of a literal or of a name
//      are of the unknown type.
// 27 - an option type former too
// 28 - the key of a map type is checked only where the check reads no super type list and no attribute of a class; a
//      parameter or type variable in `type{..}` is not handled
// 29 - TypeExpressionQuery handles an expression in the body of a function or under the value of a data definition, the type
//      of a local, where a name closes no ring of types
// 30 - not any more: the analysis of the root analyzes the type of a local. An expression in the body of a function closes no
//      ring of types, which GetRingUse tells by where the expression is; IsMapKeyTypeChecked
// 31 - an identifier that means data, a function, a module or a module alias is what the legacy compiler makes of it: no
//      type, which what reads it reports, or the unknown type with the glitch of the identifier. A name that nothing has is
//      reported, and is the unknown type. Data in an option type former is reported there. `Self` is no type. A `where`
//      reports what is no range, and takes `Inf` as a bound of a float. An expression under the value of data closes no
//      ring of types.
// 32 - data of a module that is written after the definition the expression is in has no type yet: the legacy compiler's
//      glitch, and the unknown type. Not handled: data of another snippet, a use in a definition that an expression analyzed
//      before the data's type may name, every use in a ring of types that has data, and a function that
//      is not called in a ring of signatures. A local typed by a parameter of a function whose signature the expression is
//      not in is not handled. The search for a name in the other modules asks each module for the name alone.
// 33 - data of a module that is written before the definition the expression is in has its type, whatever names that
//      definition earlier
// 34 - a `class`, `struct`, `interface`, `enum`, `union` or `module` macro is reported, and is the unknown type
// 35 - a ring of types is closed at the uses of its first definition in the source alone: such a use is reported, of a
//      type alias on the identifier and of a function on the function's definee, and is of the unknown type; any other use
//      in the ring asks for the type. A use in a ring through the class of a parametric type is not handled, in a member
//      of that class too.
// 36 - a name that means members of a class of which one may override another is answered with no override link read: an
//      identifier of it is not handled, a call of methods is a method as the callee, and the word of a type former with such
//      a name is no type former. An identifier that means an instance member is reported in an expression of a data member
//      of a class, struct or interface, of each member it means. Every element of a tuple type is analyzed.
// 37 - where the caller has the names checked (FTypeExpressionScope::UseChecks), each identifier is checked as a use by
//      the one function of each rule (DefinitionUseChecks.h), the identifiers of its qualifier and of the left of its dot
//      too, and a function that returns a class is answered once it is known to be no attribute. An expression with a
//      check that is not handled is not handled. A query that answers a type checks none.
// 38 - the effects of what is written in a package uploaded before 31.00, where `decides` sets what `computes` does too
// 39 - the 3506 of a name nothing is found of has the hint of the modules that have the name, or the version it is
//      available from
// 40 - a variant of a union in type position is not handled; the value domain of a variant closes no ring of types
// 41 - a value whose type is a union is no type
// 42 - the key of a map type that is, or is made of, a union is checked where its payload types are made apart from the
//      expression, and the map type is not handled where they are not
// 43 - a value where a type is read that can denote no type is of the unknown type: a tuple, `array{..}`, `map{..}`,
//      `option{..}`, the negation of a number and arithmetic of the built-in operators
// 44 - `if`, `X^`, `for(..){..}` and `case(..){..}` where a type is written are reported as not implemented there and are
//      of the unknown type
// 45 - a name nothing is found of is reported with no further lookup of the extension methods of the name, and an
//      extension method named where a type is written is a function identifier
// 46 - a name whose definitions are two or more and none of them accessible
// 47 - a name whose qualifier is a path that is an error
// 48 - a call of a parametric type that has not one argument for each parameter
// 49 - a name with a qualifier that nothing is found of: the qualifier is a name that is unknown or no scope, or a scope
//      with no definition of the name
// 50 - an instance of a parametric union in a type position, and the value domain of a variant of one
// 51 - a parametric type with an argument that is no type, and a call of a type in a type position
// 52 - a call of a function with no return type whose body is a type expression is the type the body denotes
// 53 - such a call that has not one argument for each parameter is the unknown type
// 54 - an instance of a parametric type whose parameter is bounded above by a class or `comparable`, or requires a
//      castable or concrete type: the instance is of the argument, and where the names are checked an argument outside
//      the bound or without the constraint is reported. Not handled in a super type.
// 55 - a type alias as the argument of such a parameter: the constraints of the alias (GetTypeAliasConstraints, which the
//      analysis of a body shares)
// 56 - an instance of a parametric class as such an argument is concrete as the name of its class is in the scope of the
//      use, and never castable; a call of any other function there is not handled; `type{..}` has no constraints
// 57 - a call of a built-in function of explicit type parameters that returns a type, `weak_map(k, v)`
// 58 - of a `where`: a call, arithmetic and a qualified name as an operand, and a left hand side that is no definition
// 59 - a placeholder, `stub{..}`
// 60 - the key of `weak_map(k, v)` is held against its bound where the names are checked
// 61 - a name with no context that means several definitions: the one that is left of a type and its aliases, or of one
//      definition and modules, the unknown type of several types, and the type among functions; two definitions that
//      name one instance of a parametric type, or a type made of it, are not handled
// 62 - `block{..}` where a type is written: in a signature what its one expression denotes, and no type if it is empty;
//      in a module an error of the macro
// 63 - the word of a built-in macro where a type is written is reported, and is of the unknown type
// 64 - a definition where a type is written: data of a type that is no type of types, and a function with no parameters, are no type
// 65 - a `type`, class, enumeration, union or module macro with clauses it does not take is reported where a type is written
// 66 - `loop`, `sync`, `race`, `rush`, `branch` and `defer` where a type is written, a class, enumeration or union that is
//      called, and the construction of a variant of a union, are of the unknown type
// 67 - a call of a type that is not handled and is a value reports nothing of its arguments
// 68 - a `type{..}` whose expression is a value is of the unknown type
// 69 - a name as the expression of a `type{..}`: data or a method of a class is analyzed as a value; a value whose type has the
//      unknown type in it is not reported
// 70 - a call of the word of a built-in macro is reported and is of the unknown type
// 71 - so is a name or a call that has the word left of a dot, as a qualifier or in what it calls; `logic{..}`, `c{..}` of a
//      class and a range are of the unknown type
// 72 - a call of a built-in type that is no type of types is of the unknown type
// 73 - says of a value in type position whether its type is a function type
// 74 - a data member of a class named in the value domain of a member of that class written at or before it has no type
//      yet (3502); a `var` or `live` of a module that is initialized after the data whose value domain names it is 3502
// 75 - not so of a member with no value domain, which is not handled
// 76 - a data member of a class written before the member that names it, of that class or of one it inherits from in the
//      same snippet, is a value where its value domain names nothing but types and members; one of a class it inherits
//      from written at or after it has no type yet; so in the signature of a method
// 77 - a name used in a package with a compat constraint root is looked up
// 78 - a type alias or a type defined in a type of a module's definition is the type it defines; in a class that is written
//      in the value domain of data of a module, a name of data that is initialized after that data is reported
// 79 - a call of a parametric type with not one argument for each parameter is reported where an argument is a type former,
//      a tuple, an instance or the name of a type
// 80 - a call of a function of a module that returns no type is the unknown type
// 81 - attributes on a name that means a type are reported; a value with a `class`, `struct`, `interface`, `enum`, `union` or
//      `module` macro under it that has a definition in it is of the unknown type; a map type whose key is made of a union
//      whose payload types are not known here is made where a validation checks the key; a type alias of the unknown type
//      as a type argument has every constraint
// 82 - a call of a function of a module with no type variable that returns a type of types denotes the types of that type
// 83 - data with a value domain and no value that is the expression of a `type{..}` makes the unknown type of the macro
// 84 - a call of a parametric type in the value domain or signature of a member of its own class, or of a class whose members
//      lead back to it, is of the function as written: its arguments are the type variables of its parameters, or 3509
// 85 - where the names are checked, the type of a parameter of a parametric type flows into a type variable of a `where`
//      that is its argument before the variable has its type
// 86 - the name of a built-in class that is the expression of a `type{..}` is reported as an attribute and as no function
//      declaration
// 87 - a map key that is made of a type variable whose bound is not known yet is not read: its check is not made
// 88 - a call of a parametric type in its own class with an argument that is or may be made of a type variable of a `where`
//      not analyzed yet is not handled; in the super types of its class it is no class only where it is the super type
//      itself; data of a module written after the class of a parametric type has its type in a member of that class
//      unless its type leads to the function
// 89 - a closed function with no effect but `computes`, `reads` and `dictates` is a function in type position, a variant of
//      a union that is not called too: reported where a type is read, with the types of its parameters and of what it returns;
//      a call of data of a module that is a function whose result is no type is a value
// 90 - a ring is asked of a definition written in a type where that definition is the node the expression is of
// 91 - a call of another function of a ring that the signature of a method closes is not handled; an argument that is a
//      call of a function whose body is a type expression is not handled where the number of arguments is wrong; a use of
//      a type variable of a `where` after its type was reported as not what a parameter requires is not reported
// 92 - a name in the expression of a `type{..}` is used from the scope of the `type`; the name of a built-in class there
//      that the scope has no access to is reported as one it has access to
// 93 - a function with no body written in a type of a module or of a signature is reported as one outside a class; a
//      call of a function with type variables that returns `type` denotes the types of `type`
// 94 - a call of a function with no parameter whose body is a class keeps `castable` as a type argument
// 95 - a function with type variables in type position is no type, closed or not
// 96 - data of a module named in the value domain or signature of a member of the class of a parametric type has no type
//      yet where its own type leads to that class
// 97 - an argument of a parametric type that is a call of a function in the ring of whose body it is written is not
//      handled where it does not meet what the parameter requires, with no `concrete` of its own; a call of a function
//      with no parameter in a ring that the signature of a method closes is of that function's class
// 98 - a call of a type function that denotes a type variable of a `where` of the running signature, as `d(t)` of
//      `d(u:type) := u`, has that type variable: the handle the signature makes of it is not read
// 99 - in the signature of a function written in a body, a call of a function of that body written before it whose body
//      is a type expression is a call of that function
// 100 - data that is live by its value domain is not handled as a type
// 101 - what a parameter of a parametric type requires of a type variable of a `where` given to it has no alias, and
//      that of the first such parameter is kept where no names are checked
// 102 - a `type{..}` whose expression has a definition, `if`, `for`, `first`, `case`, `^`, `block` or a task in it is the
//      unknown type; a name there that is no type and that the analysis of types does not answer is a value
// 103 - the function of a `type{..}` may have a name of its own that is not reserved and that the scope sees no definition of
// 104 - a call of a parametric type in the ring of its body with an argument that is a class or an instance of a
//      parametric class is reported as one that is not the function's own type variable
// 105 - `d{..}` where `d` names data of a module is no type
// 106 - a definition under an `if` or an `X^` in a type of a module's definition is no member of the module
// 107 - a macro call, a call and a member whose name, callee or context starts with data of a module that has no type
//      yet is the error of that data
// 108 - and one that starts with an unknown identifier is the error of that identifier
// 109 - a call of a function with no return type whose types are made of themselves is reported on the function's
//       definee and is of the unknown type
// 110 - a call of the macro of a nominal type is no type
// 111 - a name that means two types, one of them a type variable of a `where`, is reported
// 112 - an attribute class named as an argument of a call is reported where the names are checked; the operands of the
//       type formers are kept for what validates the definition
// 113 - a super type that is a call of the other function of a ring of two is no class where that function is the one the
//       legacy compiler comes to first, and the function as written where it is the other
// 114 - a super type that is a call of another function of the ring is no class where the classes of the two are super
//       types of each other, and the function as written where they are not: no order of the two decides
// 115 - a macro whose name is the definition of data of a module is an error, reported where the data is no type
// 116 - a definition whose left side cannot be defined is reported, and is of the unknown type
// 117 - `local` that is no qualifier is reported, and is of the unknown type
// 118 - a `where` whose left side is a function with no parameters is reported as no range
// 119 - a bound that is an instance of a parametric class with no type variable in it is taken; the key of a map type that is
//       or is made of a type variable is checked when the types exist
// 120 - a call of a name that means several functions is of the one whose parameters the arguments match, where each
//       is a function of no parameter or of type parameters alone
// 121 - a call, in a member of the class of a parametric type, of a function with no return type and no parameter that is
//       of the ring of the class's body is a call of it as any other
// 122 - of a call with an argument nothing is read of a function of the name that is written with no parameter
// 123 - a call of a name that means a function and something that is none is not handled; a ring of super types that is
//       not known by the count of the arguments of a call of a name that means several functions is not handled
// 124 - arithmetic is a value where the functions of the source with the operator's name return what is no type
// 125 - a function of a name that means several whose signature the call closes a ring with is reported and is none of
//       those the call chooses among
// 126 - an identifier in a class whose extension field name is too long for a symbol is an error
// 127 - a definition in a `type{..}` whose left side cannot be defined is an error
// 128 - a definition with no left side where a type is written is an error
// 129 - `castable_subtype` and `concrete_subtype` of a type variable whose bounds are known: the variable is what it is
//       bounded by
// 130 - in a super type, an argument of a parameter whose bound is a class with no super type that is the class, or a
//       type variable the class bounds, is within the bound
// 131 - `void` in the argument of a parametric type is `true` before the argument is constrained
// 132 - a type alias in a super type of the class of a parametric type that leads back to that class is not handled
// 133 - a function that returns a class, named in the expression of a `type{..}`, is the analysis of expressions' with
//       the checks of its use too: an attribute function is reported once
// 134 - a value whose type has the unknown type in it denotes the unknown type
static constexpr uint32 GTypeExpressionQueryVersion = 134;

struct FTypeExpressionWords
{
	static constexpr bool bUsesPackedSerializer = true;

	// The callee of a tuple type
	FOffsetString TupleCall;

	// The name of the class of `<intrinsic>`
	FOffsetString IntrinsicClass;

	// The names AnalyzeIdentifier takes before any lookup
	TOffsetArray<FOffsetString> ReservedNames;

	// The names of operators that are reserved (IsReservedOperatorSymbol)
	FOperatorNames Operators;

	// `Self`, and `Inf` of the built-in definitions
	FOffsetString SelfName;
	FOffsetString InfName;

	// `local`, from the Verse version LocalVersion on
	FOffsetString LocalName;
	uint32 LocalVersion = 0;
};
NESS_REFLECT_STRUCT(, FTypeExpressionWords, void, TupleCall, IntrinsicClass, ReservedNames, Operators, SelfName, InfName, LocalName, LocalVersion);

// From the reserved symbols of the legacy compiler
static FTypeExpressionWords MakeTypeExpressionWords()
{
	FTypeExpressionWords Words;
	Words.TupleCall = uLang::CUTF8String(VerseLegacy::GetReservedSymbol(VerseLegacy::EReservedSymbol::Tuple));
	Words.IntrinsicClass = "intrinsic";

	// The innate macros, of whatever version, `Self`, `super` and `local`
	const FMacroWords MacroWords = MakeMacroWords();
	Words.ReservedNames.Append(MacroWords.Words);
	Words.ReservedNames.Append(MacroWords.AwaitWords);
	Words.ReservedNames.Add(MacroWords.BatchWord);
	Words.ReservedNames.Add(MacroWords.FirstWord);
	Words.ReservedNames.Add(MacroWords.ProfileWord);
	Words.ReservedNames.Add(MacroWords.UnionWord);
	Words.ReservedNames.Add(uLang::CUTF8String(VerseLegacy::GetReservedSymbol(VerseLegacy::EReservedSymbol::Self)));
	Words.ReservedNames.Add(uLang::CUTF8String(VerseLegacy::GetReservedSymbol(VerseLegacy::EReservedSymbol::Super)));
	Words.ReservedNames.Add(uLang::CUTF8String(VerseLegacy::GetReservedSymbol(VerseLegacy::EReservedSymbol::Local)));
	Words.Operators = MakeOperatorNames();
	Words.SelfName = uLang::CUTF8String(VerseLegacy::GetReservedSymbol(VerseLegacy::EReservedSymbol::Self));
	Words.InfName = "Inf";
	Words.LocalName = uLang::CUTF8String(VerseLegacy::GetReservedSymbol(VerseLegacy::EReservedSymbol::Local));
	Words.LocalVersion = VerseLegacy::Verse::Version::LocalQualifiers;

	return Words;
}

struct FTypeFormerWords
{
	static constexpr bool bUsesPackedSerializer = true;

	// The callees of the types of types
	FOffsetString SubtypeCall;
	FOffsetString CastableSubtypeCall;
	FOffsetString ConcreteSubtypeCall;
	FOffsetString CastableConcreteSubtypeCall;

	// The callee of a generator type
	FOffsetString GeneratorCall;

	// The name of the type macro
	FOffsetString TypeMacro;

	// The name of the function of `type{_(:int):int}`
	FOffsetString Underscore;
};
NESS_REFLECT_STRUCT(, FTypeFormerWords, void, SubtypeCall, CastableSubtypeCall, ConcreteSubtypeCall, CastableConcreteSubtypeCall, GeneratorCall, TypeMacro, Underscore);

// From the reserved symbols of the legacy compiler
static FTypeFormerWords MakeTypeFormerWords()
{
	using VerseLegacy::EReservedSymbol;
	using VerseLegacy::GetReservedSymbol;

	FTypeFormerWords Words;
	Words.SubtypeCall = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::Subtype));
	Words.CastableSubtypeCall = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::CastableSubtype));
	Words.ConcreteSubtypeCall = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::ConcreteSubtype));
	Words.CastableConcreteSubtypeCall = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::CastableConcreteSubtype));
	Words.GeneratorCall = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::Generator));
	Words.TypeMacro = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::Type));
	Words.Underscore = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::Underscore));

	return Words;
}

void AddTypeExpressionAnalysis(FQueryRegistration& Registration)
{
	Registration.AddVersion(GTypeExpressionQueryVersion)
		.AddData(MakeTypeExpressionWords())
		.AddData(MakeTypeFormerWords());
	AddTypePositionValues(Registration);
	AddFunctionSignatureAnalysis(Registration);
	AddIdentifierLookup(Registration);
	AddTypeRelations(Registration);

	// For the name of the function of a `type{..}`
	AddReservedSymbols(Registration);

	// For the checks of a use of a name, which read the attributes and the access levels (it adds AddAccessLevelAnalysis)
	AddDefinitionUseChecks(Registration);
	AddAttributeAnalysis(Registration);
	AddUnknownIdentifierAnalysis(Registration);
}

static void RegisterTypeExpressionQueries(IQuerySession& Session)
{
	AddTypeExpressionAnalysis(Session.RegisterQuery(&TypeExpressionQuery, "TypeExpressionQuery"));
}
static const FQueryRegistrar GTypeExpressionQueriesRegistrar(&RegisterTypeExpressionQueries);

FFunctionMemberState GetFunctionMemberState(FFunctionState* Function, const TQueryHandle<FDefinition>& Definition)
{
	FFunctionMemberState Result;
	for (; Function != nullptr; Function = Function->Enclosing)
	{
		for (FFunctionTypeVariable& TypeVariable : Function->TypeVariables)
		{
			if (TypeVariable.Definition == Definition)
			{
				// As CreateImplicitParamTypeVariable (LSA:8877), and AnalyzeParam for an explicit type parameter (LSA:9389-9410)
				Result.Analysis = EFunctionMemberAnalysis::Analyzed;
				Result.Kind = EDefinitionKind::TypeVariable;
				Result.TypeVariable = &TypeVariable;
				return Result;
			}
		}
		const int32 DataParamIndex = Function->DataParams.IndexOfByKey(Definition);
		if (DataParamIndex != INDEX_NONE)
		{
			// The data definition CreateExplicitParamDataDefinition made (LSA:9092), with the type AnalyzeParam gave it
			Result.Analysis = EFunctionMemberAnalysis::Analyzed;
			Result.DataType = Function->DataParamTypes[DataParamIndex];
			return Result;
		}
		if (Function->bAnalyzingParams && Definition.Get()->Scope == Function->Scope)
		{
			Result.Analysis = EFunctionMemberAnalysis::BeforeType;
			Result.Function = Function;
			return Result;
		}
	}

	return Result;
}

FFunctionState* FindInnerState(FFunctionState* Enclosing, const TQueryHandle<FDefinition>& Definition)
{
	if (Enclosing != nullptr)
	{
		for (const TUniquePtr<FFunctionState>& Inner : Enclosing->Inner)
		{
			if (Inner->Function == Definition)
			{
				return Inner.Get();
			}
		}
	}

	return nullptr;
}

FFunctionTypeVariable* FindUnknownBound(FFunctionState* Function, const TQueryHandle<FType>& Type)
{
	for (; Function != nullptr; Function = Function->Enclosing)
	{
		for (FFunctionTypeVariable& TypeVariable : Function->TypeVariables)
		{
			if (!TypeVariable.NegativeType.Identity.IsZero() && TQueryHandle<FType>(TypeVariable.Variable) == Type)
			{
				return &TypeVariable;
			}
		}
	}

	return nullptr;
}

const FTypeType* AsTypeType(FFunctionState* Function, const TQueryHandle<FType>& Type)
{
	return FindUnknownBound(Function, Type) != nullptr ? nullptr : GetNormalType(Type).Get()->As<FTypeType>();
}

FTypeExpressionScope FTypeExpressionScope::MakeFunctionScope(FFunctionState& InFunction) const
{
	FTypeExpressionScope FunctionScope = *this;
	FunctionScope.Scope = InFunction.Scope;
	FunctionScope.Function = &InFunction;
	return FunctionScope;
}

bool GetMemberScope(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FScope>& Scope, const SAstNodeRef& Root, FFunctionState& OutFunction, FTypeExpressionScope& OutScope)
{
	OutScope = FTypeExpressionScope{Scope, Root, nullptr};

	const FScope& MemberScope = *Scope.Get();
	if ((MemberScope.Kind == EScopeKind::Class || MemberScope.Kind == EScopeKind::Union) && MemberScope.Parent.Get()->Kind == EScopeKind::Function)
	{
		// The class or union of a parametric type is in the function's scope, and each type variable of the function is itself
		// in it (AnalyzeClass in the function's body, LSA:6222-6231, AnalyzeMacroCall_Union, LSA:7116-7122): a member names the
		// variables the function's signature has
		if (!MakeParametricTypeState(Context, Project, MemberScope.Type, OutFunction))
		{
			// TODO: the members of the class or union of a function whose signature is not handled, as one that is used in
			// its own body: its return types are flow types (Generalized, ValidateFunctionBody). Waits for flow types.
			return false;
		}
		check(OutFunction.Scope == MemberScope.Parent);
		OutScope.Function = &OutFunction;
	}
	return true;
}

// Whether Node, a node of the member the definition Definition is, is the value of Definition or under it
static bool IsUnderValue(const SAstNodeRef& Definition, const SAstNodeRef& Node)
{
	const VerseInc::CExpressionBase* Value = static_cast<const VerseInc::CExprDefinition&>(*Definition.Get()).Value().Get();
	if (Value == nullptr)
	{
		return false;
	}

	// What is under a node follows it in the tree's nodes, and the value is the last of what a definition has under it
	const VerseInc::SAstTree& Ast = Definition.Member.Get()->Ast;
	return Ast.FindNodeIndex(Node.Id) >= Ast.FindNodeIndex(MakeAstNodeRef(Definition, *Value).Id);
}

// Whether the function is written with a parameter
static bool HasParameters(const FDefinition& Function)
{
	const VerseInc::CExpressionBase* Element = static_cast<const VerseInc::CExprDefinition&>(*Function.Node.Get()).Element().Get();
	if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
	{
		return false;
	}
	const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Element);
	return !Invocation.GetArgument() || GetTupleTypeElements(Invocation).Num() != 0;
}

ERingUse GetRingUse(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const TQueryHandle<FDefinition>& Target)
{
	if (Scope.bSuperType)
	{
		// No query reads the super types of a class to know a type. The legacy compiler runs the super types task of a class
		// at a use of the class (LSA:13671), and makes an error of a type alias in a super type whose own task is then in
		// progress. Whether it is depends on which of the two it comes to first. With everything known the alias has its type.
		// TODO: the class of a function with parameters, whose super types the legacy compiler analyzes with the body where
		// the function is first used. An alias there that leads back to that body is an error in every order: of the alias
		// where its task is the first, and if not of the call it leads to, which is then of the function as written. With a
		// function with no parameter on the way it is by order, as that call is no error.
		const EDeclarationKind Kind = Target.Get()->Kind;
		if (HasTypeDependencies(Kind) && Kind != EDeclarationKind::Function && Kind != EDeclarationKind::Data && IsModuleOrSnippet(*Target.Get()->Scope.Get()))
		{
			const TConstArrayView<TQueryHandle<FDefinition>> RingBodies = Context.Execute(TypeDependenciesQuery, Project, Target).Get()->RingBodies;
			const bool bOfRing = RingBodies.ContainsByPredicate([&Scope](const TQueryHandle<FDefinition>& Body)
				{ return Body.Get()->Node.Id.Hash == Scope.Root.Id.Hash && Body.Get()->Node.Member == Scope.Root.Member; });
			if (bOfRing && !RingBodies.ContainsByPredicate([](const TQueryHandle<FDefinition>& Body) { return !HasParameters(*Body.Get()); }))
			{
				return ERingUse::ThroughBody;
			}
		}
		return ERingUse::None;
	}
	if (Scope.bAttribute)
	{
		return ERingUse::None;
	}
	if (!HasTypeDependencies(Target.Get()->Kind) || !IsModuleOrSnippet(*Target.Get()->Scope.Get()))
	{
		// Nothing more is read of Target, or it is a member of a class, which is in no ring
		return ERingUse::None;
	}

	// The scope the member the expression is in is written in: around the functions whose signature the expression is in
	TQueryHandle<FScope> MemberScope = Scope.Scope;
	while (MemberScope.Get()->Kind == EScopeKind::Function)
	{
		MemberScope = MemberScope.Get()->Parent;
	}
	TQueryHandle<FDefinition> Running;
	const bool bInClass = MemberScope.Get()->Kind == EScopeKind::Class || MemberScope.Get()->Kind == EScopeKind::Union;
	if (MemberScope.Get()->Kind == EScopeKind::Union)
	{
		// The value domain of a variant: no query reads it to know another type, so it closes no ring. Of the union that is
		// the body of a function, the legacy compiler analyzes the value domains where the function is first used, as the
		// members of the class of one below.
		Running = MemberScope.Get()->Type;
		if (MemberScope.Get()->Parent.Get()->Kind != EScopeKind::Function || !IsModuleOrSnippet(*Running.Get()->Scope.Get()))
		{
			return ERingUse::None;
		}
	}
	else if (bInClass)
	{
		// A member of a class: no query reads its type or signature to know another type, so it closes no ring. Of the class
		// that is the body of a function, the legacy compiler analyzes the value domains and signatures of the members where
		// the function is first used: they are of the function's body (FTypeDependencies::RingOfBody).
		Running = MemberScope.Get()->Type;
		if (MemberScope.Get()->Parent.Get()->Kind != EScopeKind::Function || !IsModuleOrSnippet(*Running.Get()->Scope.Get()))
		{
			return ERingUse::None;
		}

		// The member of the class's body, which GetScopeMember finds by the definition of the body alone
		FScope Body;
		Body.Definition = Running.Get()->Node;
		const SAstNodeRef Member = GetScopeMember(Body, Scope.Root);
		if (Member.Get() == nullptr || Member.Get()->GetNodeType() != VerseInc::EAstNodeType::Definition || IsUnderValue(Member, Scope.Root))
		{
			// The value of a member or the body of a method, which is analyzed after the types
			return ERingUse::None;
		}
	}
	else
	{
		// The definition the expression is in: a top-level member of a snippet, or a member of the body of a `module{..}`
		const SAstNodeRef RunningNode = GetScopeDeclaration(Context, MemberScope, Scope.Root);
		Running = Context.Execute(DefinitionQuery, RunningNode, TLazyQueryHandle<FScope>(MemberScope), EDefinitionSite::Member);
		if (!HasTypeDependencies(Running.Get()->Kind))
		{
			// Nothing reads the type of the running definition
			return ERingUse::None;
		}
		if ((Running.Get()->Kind == EDeclarationKind::Function || Running.Get()->Kind == EDeclarationKind::Data) && IsUnderValue(RunningNode, Scope.Root))
		{
			// The body of a function or the value of data, which no query reads to know a type or a signature: the type of a
			// local. Of data it rests on no type query running DataDefinitionValueQuery: only the collection of glitches and
			// the dump do.
			return ERingUse::None;
		}
	}

	const FTypeDependencies& Dependencies = *Context.Execute(TypeDependenciesQuery, Project, Running).Get();
	checkf(Dependencies.References.Contains(Target), TEXT("A type expression of %hs uses %hs, which ProjectTypeDependenciesQuery did not find."),
		Running.Get()->Name.AsCString(), Target.Get()->Name.AsCString());
	if (bInClass)
	{
		// A function with no parameter whose signature reads its body is called as written whether it is of the ring or
		// not: of it the two are one type, and its signature reads no member of a class
		return Dependencies.RingOfBody.Contains(Target) && !IsTypeFunctionWithNoParameter(Context, *Target.Get()) ? ERingUse::ThroughBody : ERingUse::None;
	}
	if (!Dependencies.Ring.Contains(Target))
	{
		return Dependencies.BodyRing.Contains(Target) ? ERingUse::ThroughBody : ERingUse::None;
	}
	if (Dependencies.Ring.ContainsByPredicate([](const TQueryHandle<FDefinition>& Member) { return Member.Get()->Kind == EDeclarationKind::Data; }))
	{
		return ERingUse::HasData;
	}
	return Dependencies.Closing.Contains(Target) ? ERingUse::Closes : ERingUse::None;
}

// The function whose body the expression is analyzed with, where the body of Target, a function, is that body or leads to it
// and back: the expression is a super type of the class that is the body of a function, or in the value domain or signature
// of a member of it, or in the value domain of a variant of the union that is. The legacy compiler analyzes these where the
// first of the functions is used, and a call of one of them made before all are analyzed is of the function as written, not
// of an instance of it (Generalized, LSA:23853-23856). Null if there is none.
static TQueryHandle<FDefinition> GetBodyRingFunction(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const TQueryHandle<FDefinition>& Target)
{
	if (Scope.bAttribute || !IsModuleOrSnippet(*Target.Get()->Scope.Get()))
	{
		return {};
	}
	TQueryHandle<FScope> MemberScope = Scope.Scope;
	while (MemberScope.Get()->Kind == EScopeKind::Function)
	{
		MemberScope = MemberScope.Get()->Parent;
	}
	TQueryHandle<FDefinition> Running;
	if (Scope.bSuperType)
	{
		// The function the class is the body of is the definition the scope's root is: one of the ring of Target
		for (const TQueryHandle<FDefinition>& Body : Context.Execute(TypeDependenciesQuery, Project, Target).Get()->BodiesOfRing)
		{
			if (Body.Get()->Node.Id.Hash == Scope.Root.Id.Hash && Body.Get()->Node.Member == Scope.Root.Member)
			{
				return Body;
			}
		}
		return {};
	}
	else
	{
		const EScopeKind Kind = MemberScope.Get()->Kind;
		if ((Kind != EScopeKind::Class && Kind != EScopeKind::Union) || MemberScope.Get()->Parent.Get()->Kind != EScopeKind::Function)
		{
			return {};
		}
		Running = MemberScope.Get()->Type;
		if (Kind == EScopeKind::Class)
		{
			FScope Body;
			Body.Definition = Running.Get()->Node;
			const SAstNodeRef Member = GetScopeMember(Body, Scope.Root);
			if (Member.Get() == nullptr || Member.Get()->GetNodeType() != VerseInc::EAstNodeType::Definition || IsUnderValue(Member, Scope.Root))
			{
				// The value of a member or the body of a method, which is analyzed after the types
				return {};
			}
		}
	}
	if (Running.IsNullOrEmpty() || !IsModuleOrSnippet(*Running.Get()->Scope.Get()) || !Context.Execute(TypeDependenciesQuery, Project, Running).Get()->BodiesOfRing.Contains(Target))
	{
		return {};
	}
	return Running;
}

// Whether Invocation is one of the super types of the class that is the body of Function, and not a part of one
static bool IsSuperTypeItself(IQueryContext& Context, const TQueryHandle<FDefinition>& Function, const VerseInc::CExprInvocation& Invocation)
{
	EClassDefinitionKind ClassKind = EClassDefinitionKind::Class;
	const VerseInc::CExprMacroCall* MacroCall = GetClassMacroCall(Context, *Function.Get(), ClassKind);
	if (MacroCall == nullptr || MacroCall->Clauses().Num() < 2)
	{
		return false;
	}
	for (const uLang::TSRef<VerseInc::CExpressionBase>& SuperTypeAst : MacroCall->Clauses()[0].Exprs())
	{
		if (&*SuperTypeAst == &Invocation)
		{
			return true;
		}
	}
	return false;
}

// As a CExprError of the legacy compiler: its type is the unknown type, and so are the types it denotes (GetTypeTypes)
static void SetUnknownType(IQueryContext& Context, FTypeExpression& Result)
{
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
	Result.PositiveType = Result.NegativeType;
	Result.Definition = TQueryHandle<FDefinition>();
}

// An expression that is analyzed and is a value of no type of types: what a reader makes of it is GetTypeTypes or GetFunctionTypes
static void SetNotType(FTypeExpression& Result, const char* ErrorDesc)
{
	Result.Kind = ETypeExpressionKind::NotType;
	Result.ErrorDesc = ErrorDesc;
}

// What stands in the place of Node, an expression that is analyzed and is no type: of an option type former the data in it,
// which AnalyzeOptionTypeFormer leaves there (LSA:15135-15146). A former that stays denotes an option, a type.
static const VerseInc::CExpressionBase& GetPlacedExpression(const VerseInc::CExpressionBase& Node)
{
	const VerseInc::CExpressionBase* Placed = &Node;
	while (Placed->GetNodeType() == VerseInc::EAstNodeType::Invoke_OptionFormer)
	{
		Placed = static_cast<const VerseInc::CExprOptionTypeFormer&>(*Placed).GetInnerTypeAst().Get();
	}
	return *Placed;
}

PRAGMA_DISABLE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS
bool IsNoSubtypeOfTypeKind(ETypeKind Kind)
{
	switch (Kind)
	{
	case ETypeKind::Logic:
	case ETypeKind::Int:
	case ETypeKind::Rational:
	case ETypeKind::Float:
	case ETypeKind::Char8:
	case ETypeKind::Char32:
	case ETypeKind::Path:
	case ETypeKind::Range:
	case ETypeKind::Class:
	case ETypeKind::Module:
	case ETypeKind::Enumeration:
	case ETypeKind::Union:
	case ETypeKind::Array:
	case ETypeKind::Generator:
	case ETypeKind::Map:
	case ETypeKind::Option:
	case ETypeKind::Tuple:
		return true;
	default:
		return false;
	}
}
PRAGMA_RESTORE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS

void AnalyzeValueTypeTypes(IQueryContext& Context, const FTypeExpressionScope& Scope, const TQueryHandle<FType>& Type, const char* ErrorDesc, FTypeExpression& Result)
{
	if (IsUnknownType(Type))
	{
		// An expression whose type is the unknown type, or has it in it, is an error that was reported where it was made:
		// it denotes the unknown type, as its own type is a positive type (LSA:24135-24141)
		Result.Kind = ETypeExpressionKind::IsType;
		Result.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
		Result.PositiveType = Result.NegativeType;
		Result.Definition = TQueryHandle<FDefinition>();
		return;
	}
	if (const FTypeType* TypeType = AsTypeType(Scope.Function, Type))
	{
		// TODO: the constraints of the type of types (STypeTypes::_Constraints)
		Result.Kind = ETypeExpressionKind::IsType;
		Result.NegativeType = TypeType->NegativeType;
		Result.PositiveType = TypeType->PositiveType;
		return;
	}

	const FType& NormalType = *GetNormalType(Type).Get();
	if (NormalType.Kind == ETypeKind::Function)
	{
		Result.bFunctionValue = true;

		// For now, only `<computes><reads><dictates>` functions are supported in type position
		const FFunctionType& FunctionType = *NormalType.As<FFunctionType>();
		const FEffectSets& EffectSets = Context.Execute(BuiltInTableQuery).Get()->EffectSets;
		if (!FunctionType.bClosed || !(EffectSets.Computes | EffectSets.Reads | EffectSets.Dictates).HasAll(FunctionType.Effects))
		{
			SetNotType(Result, ErrorDesc);
			return;
		}
		Result.Kind = ETypeExpressionKind::IsFunction;
		Result.NegativeType = FunctionType.ParamsType;
		Result.PositiveType = FunctionType.ReturnType;
		Result.Effects = FunctionType.Effects;
		Result.ErrorDesc = ErrorDesc;
	}
	else if (IsNoSubtypeOfTypeKind(NormalType.Kind))
	{
		// IsSubtype is not asked: of a class it reads the super types, which may be those being analyzed
		SetNotType(Result, ErrorDesc);
	}

	// TODO: any other type, by IsSubtype of it and `type`, and the flow types of one that is a subtype: `false`, a type
	// variable (LSA:23575-23593). Waits for flow types.
}

// The definition the expression of Scope is in if that is a member of a snippet or of the body of a `module{..}`, else null
static TQueryHandle<FDefinition> GetRunningModuleMember(IQueryContext& Context, const FTypeExpressionScope& Scope)
{
	TQueryHandle<FScope> MemberScope = Scope.Scope;
	while (MemberScope.Get()->Kind == EScopeKind::Function)
	{
		MemberScope = MemberScope.Get()->Parent;
	}
	if (!IsModuleOrSnippet(*MemberScope.Get()))
	{
		return TQueryHandle<FDefinition>();
	}
	return Context.Execute(DefinitionQuery, GetScopeMember(*MemberScope.Get(), Scope.Root), TLazyQueryHandle<FScope>(MemberScope), EDefinitionSite::Member);
}

// Whether a glitch on Node is reported: it has a Vst node of its own. What reports on a node with none is not handled.
static bool HasVstNode(const VerseInc::CExpressionBase& Node)
{
	return !Node.GetMappedVstNode().Member.IsNullOrEmpty();
}

// As Instantiate of a function whose type task is in progress (LSA:23816-23826): the glitch of a use that closes a ring of
// types, on the definee of Function, which may be in another definition than the use. False if the definee has no Vst node
// of its own: nothing is reported, and the use is not handled.
static bool ReportSignatureDependsOnItself(const FTypeExpressionScope& Scope, const FDefinition& Function)
{
	const VerseInc::CExpressionBase* Node = Function.Node.Get();
	const VerseInc::CExpressionBase* Definee = Node != nullptr && Node->GetNodeType() == VerseInc::EAstNodeType::Definition
		? static_cast<const VerseInc::CExprDefinition&>(*Node).Element().Get() : nullptr;
	if (Definee == nullptr || !HasVstNode(*Definee))
	{
		return false;
	}
	ReportGlitch(Scope, *Definee, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
		uLang::CUTF8String("The signature of function `%s` depends on itself.", Function.Name.AsCString()));
	return true;
}

// As RequireTypeIsNotRecursive of Instantiate (LSA:23862-23863), of a function whose types are made of themselves: the
// glitch of a use, on the definee of Function. False if the definee has no Vst node of its own: nothing is reported, and
// the use is not handled.
static bool ReportTypeMadeOfItself(const FTypeExpressionScope& Scope, const FDefinition& Function)
{
	const VerseInc::CExpressionBase* Node = Function.Node.Get();
	const VerseInc::CExpressionBase* Definee = Node != nullptr && Node->GetNodeType() == VerseInc::EAstNodeType::Definition
		? static_cast<const VerseInc::CExprDefinition&>(*Node).Element().Get() : nullptr;
	if (Definee == nullptr || !HasVstNode(*Definee))
	{
		return false;
	}
	ReportGlitch(Scope, *Definee, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Recursive types are not yet implemented.");
	return true;
}

// As the test that an initializer names no variable that is initialized after it (LSA:13993-14012), of Data, data of a
// module named in the expression of Scope. The data member being analyzed is the definition whose value domain the
// expression is in (LSA:21782).
static bool IsInitializedAfterRunning(IQueryContext& Context, const FTypeExpressionScope& Scope, const TQueryHandle<FDefinition>& DataHandle)
{
	const FDefinition& Data = *DataHandle.Get();
	TQueryHandle<FDefinition> Running = GetRunningModuleMember(Context, Scope);
	if (Running.Identity.IsZero())
	{
		// In a class that is written in the value domain of data of a module
		Running = GetDataAroundScope(Context, Scope.Scope);
	}
	if (Running.Identity.IsZero() || Running.Get()->Kind != EDeclarationKind::Data || !(GetModule(*Running.Get()) == GetModule(Data)))
	{
		return false;
	}

	const auto GetSnippet = [](TQueryHandle<FScope> Snippet)
	{
		while (Snippet.Get()->Kind != EScopeKind::Snippet)
		{
			Snippet = Snippet.Get()->Parent;
		}
		return Snippet;
	};
	return GetSnippet(Running.Get()->Scope) != GetSnippet(Data.Scope)
		|| Context.Execute(DefinitionOrdinalQuery, Running).Get()->IsAtOrBefore(*Context.Execute(DefinitionOrdinalQuery, DataHandle).Get());
}

// As the `Self` case of AnalyzeIdentifier (LSA:14805-14841) and MaybeFunctionTypes, for `Self` in type position
static void AnalyzeSelf(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier, FTypeExpression& Result)
{
	if (Identifier.HasAttributes() || Identifier.Qualifier() || !HasVstNode(Identifier))
	{
		// TODO: attributes (MaybeAppendAttributesNotAllowedError) and a qualifier on `Self`, ErrSemantic_Unsupported
		return;
	}

	// There is a `Self` in the members of a class (AnalyzeClass, LSA:6307-6309)
	TQueryHandle<FScope> MemberScope = Scope.Scope;
	while (MemberScope.Get()->Kind == EScopeKind::Function)
	{
		MemberScope = MemberScope.Get()->Parent;
	}
	if (IsModuleOrSnippet(*MemberScope.Get()))
	{
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_UnexpectedIdentifier, "`Self` may only be used in an instance scope.");
		SetUnknownType(Context, Result);
		return;
	}
	check(MemberScope.Get()->Kind == EScopeKind::Class);

	// The data member being analyzed is the one whose value domain the expression is in (LSA:21782): the member of the
	// class's body, which GetScopeMember finds by the definition of the body alone
	FScope Body;
	Body.Definition = MemberScope.Get()->Type.Get()->Node;
	const TQueryHandle<FDefinition> Running = Context.Execute(DefinitionQuery, GetScopeMember(Body, Scope.Root), TLazyQueryHandle<FScope>(MemberScope), EDefinitionSite::ClassMember);
	if (Running.Get()->Kind == EDeclarationKind::Data)
	{
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "`Self` in an instance variable initializer is not yet implemented.");
	}

	// A CExprSelf, whose type is the class: no type of types
	SetNotType(Result, "'Self'");
}

// The member of a module or of a class that the expression of Scope is in, null where it is in neither
static TQueryHandle<FDefinition> GetRunningMember(IQueryContext& Context, const FTypeExpressionScope& Scope)
{
	TQueryHandle<FScope> MemberScope = Scope.Scope;
	while (MemberScope.Get()->Kind == EScopeKind::Function)
	{
		MemberScope = MemberScope.Get()->Parent;
	}
	if (IsModuleOrSnippet(*MemberScope.Get()))
	{
		return Context.Execute(DefinitionQuery, GetScopeMember(*MemberScope.Get(), Scope.Root), TLazyQueryHandle<FScope>(MemberScope), EDefinitionSite::Member);
	}
	if (MemberScope.Get()->Kind != EScopeKind::Class)
	{
		return TQueryHandle<FDefinition>();
	}

	// The member of the class's body, which GetScopeMember finds by the definition of the body alone
	FScope Body;
	Body.Definition = MemberScope.Get()->Type.Get()->Node;
	return Context.Execute(DefinitionQuery, GetScopeMember(Body, Scope.Root), TLazyQueryHandle<FScope>(MemberScope), EDefinitionSite::ClassMember);
}

// The use a name in an expression of Scope is checked as, where the names are checked (FTypeExpressionScope::UseChecks)
static FDefinitionUse MakeDefinitionUse(const FTypeExpressionScope& Scope)
{
	FDefinitionUse Use = *Scope.UseChecks;
	Use.Scope = Scope.Scope;
	return Use;
}

// The checks of a use of Definition, which Identifier means (ResolveIdentifierToDefinition, LSA:13763-13769), and of each
// name of its qualifier and of what is on the left of its dot, which LookupIdentifier analyzed. False if one is not handled.
// None is made where the names are not checked: a type and a level read this analysis, and a check reads both.
static bool RequireUsableIdentifier(const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier, const TQueryHandle<FDefinition>& Definition)
{
	if (Scope.UseChecks == nullptr)
	{
		return true;
	}

	const FDefinitionUse Use = MakeDefinitionUse(Scope);
	bool bHandled = true;
	if (Identifier.Qualifier() && !IsLocalQualifier(Use.Context, Use.Scope, *Identifier.Qualifier()))
	{
		// `(local:)` names no definition
		bHandled = RequireUsableQualifier(Use, *Identifier.Qualifier()) && bHandled;
	}
	if (Identifier.Context())
	{
		bHandled = RequireUsableNames(Use, *Identifier.Context()) && bHandled;
	}
	bHandled = RequireUsable(Use, Identifier, Definition) && bHandled;
	return bHandled;
}

// As the loop over what a lookup found (LSA:15081-15104), for Identifier in type position, which names an instance member:
// reported where the expression is of a data member of a class, struct or interface (_Context._DataMembers, LSA:21782)
static void ReportInstanceMemberUse(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier, const uLang::CUTF8String& Name)
{
	const TQueryHandle<FDefinition> Running = GetRunningMember(Context, Scope);
	if (Running.Identity.IsZero() || Running.Get()->Kind != EDeclarationKind::Data || Running.Get()->Scope.Get()->Kind != EScopeKind::Class)
	{
		return;
	}
	ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
		uLang::CUTF8String("Accessing instance member `%s` from this scope is not yet implemented.", Name.AsCString()));
}

// Identifier in type position, a name of which means members of a class of which one may override another
// (GetOverriddenMembers): no name of it is looked up
static void AnalyzeOverriddenMemberIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier)
{
	if (!Identifier.Qualifier() && !Identifier.Context())
	{
		// Each of the members is an instance member, and the legacy compiler, which has no override link where it analyzes a
		// type, finds every one: reported of each that is accessible (LSA:15081-15104)
		const uLang::CUTF8String Name(Identifier._Symbol.GetText());
		for (const TQueryHandle<FDefinition>& Member : GetOverriddenMembers(Context, Scope.Scope, Name).Visible)
		{
			if (IsAccessibleFromWithNoLink(Context, Project, Member, Scope.Scope) == EAccessible::Yes)
			{
				ReportInstanceMemberUse(Context, Scope, Identifier, Name);
			}
		}
	}

	// TODO: what the name denotes: the member the override links leave (LookupName), and of data what its type denotes
	// (GetDataUse). A link reads the value domains and the signatures of the members of the name, and the expression may be in
	// one: the ring finder over the members of a class. The legacy compiler has no link where it analyzes a type and finds
	// every member of the name: ErrSemantic_AmbiguousIdentifier of data (LSA:12951-13187), and ErrSemantic_Unimplemented,
	// "Referencing an overloaded function without immediately calling it is not yet implemented", of methods.
}

// Whether Data is the one data definition among those the members of the class of Function, a parametric type, lead to
// that lead back to them
static bool IsOnlyDataOfBodyRing(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Function, const TQueryHandle<FDefinition>& Data)
{
	for (const TQueryHandle<FDefinition>& Member : Context.Execute(TypeDependenciesQuery, Project, Function).Get()->RingOfBody)
	{
		if (Member.Get()->Kind == EDeclarationKind::Data && Member != Data)
		{
			return false;
		}
	}
	return true;
}

// As the Data case of ResolveIdentifierToDefinition (LSA:13983-14087) finds Data. Data that is used before it is written
// has no type yet (LSA:14077-14083), by the position of the use; data written before the use has its type. The legacy
// compiler reports the first also of data written before, where it analyzes the definition of the use early: not followed.
// TODO: GetRunningMember, GetRunningModuleMember and AnalyzeSelf repeat one walk
EDataUse GetDataUse(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const TQueryHandle<FDefinition>& DataHandle)
{
	const FDefinition& Data = *DataHandle.Get();
	if (!IsModuleOrSnippet(*Data.Scope.Get()))
	{
		// A member of the class of the member whose value domain or signature the expression is in, written at or after that member,
		// has no type yet (LSA:14077-14083): the type tasks of the members of a class run in the order they are written.
		// A member with no value domain has the unknown type at once (LSA:21876-21889), which is a type: not handled.
		// TODO: in the class of a parametric type, where the legacy compiler does not find the member (ErrSemantic_UnknownIdentifier)
		const VerseInc::CExpressionBase* DataNode = Data.Node.Get();
		const bool bHasValueDomain = DataNode != nullptr && DataNode->GetNodeType() == VerseInc::EAstNodeType::Definition
			&& static_cast<const VerseInc::CExprDefinition&>(*DataNode).ValueDomain();
		if (bHasValueDomain && !Data.bVar && !Data.bLive && !Scope.bAttribute && Data.Scope.Get()->Kind == EScopeKind::Class
			&& Data.Scope.Get()->Type.Get()->Kind != EDeclarationKind::Function)
		{
			const TQueryHandle<FDefinition> ClassMember = GetRunningMember(Context, Scope);
			if (!ClassMember.Identity.IsZero() && (ClassMember.Get()->Kind == EDeclarationKind::Data || ClassMember.Get()->Kind == EDeclarationKind::Function)
				&& ClassMember.Get()->Scope.Get()->Kind == EScopeKind::Class
				&& ClassMember.Get()->Scope.Get()->Type.Get()->Kind != EDeclarationKind::Function && !IsUnderValue(ClassMember.Get()->Node, Scope.Root))
			{
				// A member of the class of the running member, or of a class that class inherits from: by the position of the
				// two in their snippet
				const auto GetSnippet = [](TQueryHandle<FScope> Snippet)
				{
					while (Snippet.Get()->Kind != EScopeKind::Snippet)
					{
						Snippet = Snippet.Get()->Parent;
					}
					return Snippet;
				};
				if (!(ClassMember.Get()->Scope == Data.Scope) && GetSnippet(ClassMember.Get()->Scope) != GetSnippet(Data.Scope))
				{
					// TODO: a member of a class of another snippet, which has a type if the legacy compiler came to its
					// snippet first
					return EDataUse::NotHandled;
				}
				if (Context.Execute(DefinitionOrdinalQuery, ClassMember).Get()->IsAtOrBefore(*Context.Execute(DefinitionOrdinalQuery, DataHandle).Get()))
				{
					return EDataUse::NoTypeYet;
				}

				// Written before the running member, it has its type. A ring of members is cut by the position above: the
				// type of a member is made of those written before it alone, so asking for it comes back to no member
				// written after it, where the value domain names nothing but types and members.
				if (Context.Execute(MemberTypeReadsQuery, DataHandle).Get()->bTypesAndMembersOnly)
				{
					return EDataUse::HasType;
				}
			}
		}

		// TODO: any other instance member: what its type denotes, after what ReportInstanceMemberUse reported. Its type is not
		// asked for where its value domain may read the type of a member written after it: a call, a value, a function, a
		// type alias or data of a module there.
		return EDataUse::NotHandled;
	}
	if ((Data.bVar || Data.bLive) && (Scope.bAttribute || !IsInitializedAfterRunning(Context, Scope, DataHandle)))
	{
		// TODO: a `var` or `live`, a CExprPointerToReference with the effects of a read and the error of a module's `var`
		// (LSA:14050-14074). Waits for the glitches of identifiers.
		return EDataUse::NotHandled;
	}
	if (Scope.bAttribute)
	{
		// The legacy compiler analyzes an attribute once every value domain is (Deferred_Attributes, LSA:724)
		// TODO: data with no value domain, whose type is that of its value, analyzed after the attributes
		// (Deferred_NonFunctionExpressions, LSA:22016): the use is an error (LSA:14075-14082)
		check(Data.Node.Get()->GetNodeType() == VerseInc::EAstNodeType::Definition);
		return static_cast<const VerseInc::CExprDefinition&>(*Data.Node.Get()).ValueDomain() ? EDataUse::HasType : EDataUse::NotHandled;
	}
	if (IsInitializedAfterRunning(Context, Scope, DataHandle))
	{
		return EDataUse::InitializedAfter;
	}

	const TQueryHandle<FDefinition> RunningHandle = GetRunningMember(Context, Scope);
	if (RunningHandle.Identity.IsZero())
	{
		return EDataUse::NotHandled;
	}
	const FDefinition& Running = *RunningHandle.Get();
	if (Running.Kind == EDeclarationKind::Function || Running.Kind == EDeclarationKind::Data)
	{
		if (IsUnderValue(Running.Node, Scope.Root))
		{
			// A use under the body of a function or the value of data is none before the data, wherever it is written
			// TODO: the value of a definition with no value domain, as the body of a function with no return type
			return static_cast<const VerseInc::CExprDefinition&>(*Running.Node.Get()).ValueDomain() ? EDataUse::HasType : EDataUse::NotHandled;
		}
	}
	else if (Running.Kind != EDeclarationKind::TypeAlias && Running.Kind != EDeclarationKind::TypeDefinition && Running.Kind != EDeclarationKind::TypeUnlessDefined
		&& Running.Kind != EDeclarationKind::TypeIfGenerators)
	{
		// What a type alias names and the super types of a class are told by position too.
		// TODO: an expression of any other member
		return EDataUse::NotHandled;
	}

	// By the position of the definition the expression is in
	const auto GetSnippet = [](TQueryHandle<FScope> Snippet)
	{
		while (Snippet.Get()->Kind != EScopeKind::Snippet)
		{
			Snippet = Snippet.Get()->Parent;
		}
		return Snippet;
	};
	if (GetSnippet(Running.Scope) != GetSnippet(Data.Scope))
	{
		// TODO: data of another snippet, which has a type if the legacy compiler came to its snippet first: the order of
		// the snippets of a module, of the modules of a package and of the packages
		return EDataUse::NotHandled;
	}
	const ERingUse RingUse = GetRingUse(Context, Project, Scope, DataHandle);
	if (!Context.Execute(DefinitionOrdinalQuery, DataHandle).Get()->IsAtOrBefore(*Context.Execute(DefinitionOrdinalQuery, RunningHandle).Get()))
	{
		// Used before the data is written. The members of the class that is the body of a function are analyzed where the
		// function is first used (StrongConnectFunctionVertex), after the types of the data unless the type of the data leads
		// to the function: with every type known the data has its type there.
		const FScope& RunningScope = *Running.Scope.Get();
		if (RunningScope.Kind != EScopeKind::Class || RunningScope.Parent.Get()->Kind != EScopeKind::Function || RingUse != ERingUse::None)
		{
			return EDataUse::NoTypeYet;
		}
	}

	if (RingUse == ERingUse::ThroughBody && Running.Scope.Get()->Kind == EScopeKind::Class && IsOnlyDataOfBodyRing(Context, Project, Running.Scope.Get()->Type, DataHandle))
	{
		// The type of the data leads to the class the running member is of, the body of a function. That body is analyzed
		// where the function is first used: by the type of the data, which is being analyzed then, or before it, where the
		// data has no type yet.
		// TODO: the value domain of a variant of the union that is the body of a function, the same
		return EDataUse::NoTypeYet;
	}
	if (RingUse != ERingUse::None)
	{
		// TODO: any other ring of types that has data: the definition whose task the legacy compiler comes to first finds
		// the data with no type, ErrSemantic_Unimplemented, "Can't access a data definition's value from a preceding expression."
		return EDataUse::NotHandled;
	}
	return EDataUse::HasType;
}

// As the Data case of ResolveIdentifierToDefinition (LSA:13983-14087) and MaybeFunctionTypes, for Identifier in type position,
// which means Data, a data definition of the source
static void AnalyzeDataIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier,
	const TQueryHandle<FDefinition>& DataHandle, FTypeExpression& Result)
{
	const FDefinition& Data = *DataHandle.Get();
	const EDataUse Use = GetDataUse(Context, Project, Scope, DataHandle);
	if (Use == EDataUse::NotHandled || (Use != EDataUse::HasType && !HasVstNode(Identifier)))
	{
		return;
	}
	if (Use == EDataUse::InitializedAfter)
	{
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
			"Accessing a variable from the initializer of a variable that precedes it in the same snippet, or is located in a different snippet, isn't implemented yet. "
			"You can fix this by either (1) changing the order of definitions in the same snippet, or (2) moving definitions from another snippet to this one, or (3) place the definitions in the other snippet into a submodule.");
		SetUnknownType(Context, Result);
		return;
	}
	if (Use == EDataUse::NoTypeYet)
	{
		// The identifier stays, of data with no type: what it denotes is unknown
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Can't access a data definition's value from a preceding expression.");
		SetUnknownType(Context, Result);
		return;
	}

	const FDataDefinitionType& DataType = *Context.Execute(DataDefinitionTypeQuery, Project, DataHandle).Get();
	if (DataType.Kind != EDataDefinitionTypeKind::HasType || DataType.ValueDomainEffects[EVerseEffect::Reads])
	{
		// TODO: data whose type is not handled, and data that is live by its value domain, a CExprPointerToReference with
		// the effects of a read (LSA:14064-14069)
		return;
	}
	if (!IsModuleOrSnippet(*Data.Scope.Get()) && !IsUnknownType(DataType.PositiveType) && AsTypeType(Scope.Function, DataType.PositiveType) != nullptr)
	{
		// TODO: a member of a class whose type is a type of types, which the legacy compiler makes the type `false` of
		return;
	}
	AnalyzeValueTypeTypes(Context, Scope, DataType.PositiveType, Data.Name.AsCString(), Result);
}

// As the UnionVariant case of ResolveIdentifierToDefinition (LSA:14174-14186) and MaybeFunctionTypes, for an identifier in
// type position that is not called and means Variant: a CExprUnionLiteral, whose type is the closed function that makes the
// union of the payload
static void AnalyzeUnionVariantIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const TQueryHandle<FDefinition>& Variant,
	FTypeExpression& Result)
{
	if (!IsVariantOfPlainUnion(*Variant.Get()))
	{
		// TODO: a variant of a parametric union, whose function is that of the instance the context is
		return;
	}
	for (TQueryHandle<FScope> Enclosing = Scope.Scope; !Enclosing.Identity.IsZero(); Enclosing = Enclosing.Get()->Parent)
	{
		if (Enclosing.Get()->Kind == EScopeKind::Union)
		{
			// TODO: a variant in the value domain of a variant, which may lead back to it
			return;
		}
	}
	for (const TQueryHandle<FDefinition>& Payload : GetUnionVariantReferences(Context, Variant.Get()->Scope.Get()->Type))
	{
		if (Payload.Get()->Kind == EDeclarationKind::UnionVariant || (IsSourceMember(*Payload.Get()) && GetRingUse(Context, Project, Scope, Payload) != ERingUse::None))
		{
			// TODO: a variant whose value domain names a variant, or leads back to the expression: the payload has no type
			// yet where the legacy compiler comes to the expression first
			return;
		}
	}
	const FUnionVariantType& VariantType = *Context.Execute(UnionVariantTypeQuery, Project, Variant).Get();
	if (VariantType.Kind != EUnionVariantTypeKind::HasType)
	{
		// TODO: a variant whose payload type is not handled (UnionVariantTypeQuery)
		return;
	}
	AnalyzeValueTypeTypes(Context, Scope, VariantType.ConstructorType, "union variant reference", Result);
}

// As the Function case of ResolveIdentifierToDefinition (LSA:13829-13982) and MaybeFunctionTypes, for an identifier in type
// position that is not called and means Function, a function of the source whose signature does not depend on the running one
static void AnalyzeFunctionIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier,
	const TQueryHandle<FDefinition>& FunctionHandle, FTypeExpression& Result)
{
	const FDefinition& Function = *FunctionHandle.Get();
	if (Function.Scope.Get()->Kind == EScopeKind::Class)
	{
		// TODO: a method, which is no type (ErrSemantic_ExpectedType), after what ReportInstanceMemberUse reported. Its
		// signature is not asked for (GetParametricTypeCall).
		return;
	}

	const VerseInc::CExpressionBase* Node = Function.Node.Get();
	check(Node != nullptr && Node->GetNodeType() == VerseInc::EAstNodeType::Definition);
	const FTypeExpressionWords& Words = *Context.GetQueryData<FTypeExpressionWords>();
	for (const VerseInc::CExpressionBase* Attributed = static_cast<const VerseInc::CExprDefinition&>(*Node).Element().Get(); Attributed != nullptr;
		Attributed = Attributed->GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation ? static_cast<const VerseInc::CExprInvocation&>(*Attributed).GetCallee().Get() : nullptr)
	{
		if (Attributed->_Attributes.ContainsByPredicate([&Words](const VerseInc::SAttribute& Attribute) { return IsAttributeHack(Attribute, Words.IntrinsicClass); }))
		{
			// TODO: ErrSemantic_Unimplemented, "References to overloaded, super qualified, and intrinsic functions are not yet
			// implemented." (LSA:13937-13955)
			return;
		}
	}

	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, FunctionHandle).Get();
	if (Signature.Kind != EFunctionSignatureKind::HasSignature || Signature.ExtensionFieldAccessorKind == EExtensionFieldAccessorKind::ExtensionDataMember)
	{
		// TODO: a function whose signature is not handled, and an extension data member, which is called (LSA:13958-13976)
		return;
	}
	const FFunctionType& FunctionType = *Signature.PositiveType.Get();
	if (FunctionType.Effects.bSuspends)
	{
		// TODO: a `<suspends>` RPC is ErrSemantic_AttributeNotAllowed and an error (LSA:13926-13935)
		return;
	}

	if (Scope.UseChecks == nullptr || Scope.UseChecks->bTypeScope)
	{
		// In the expression of a `type{..}` the analysis of expressions reports the use (AnalyzeValueInTypeMacro)
		if (GetNormalType(FunctionType.ReturnType).Get()->Kind == ETypeKind::Class)
		{
			// TODO: a function that returns a class. ErrSemantic_IncorrectUseOfAttributeType of an attribute class is a task
			// the legacy analyzer makes after the super types (LSA:13863-13876), and reading them here may wait for the
			// running query: the class may be the one whose super types are analyzed. The class may also close a ring of
			// types through this use, which no ring here has (3502).
			return;
		}
	}
	else if (!RequireNoAttributeFunction(MakeDefinitionUse(Scope), Identifier, FunctionHandle, GetNormalType(FunctionType.ReturnType)))
	{
		return;
	}
	if (!FunctionType.TypeVariables.IsEmpty())
	{
		// The type of the identifier is the instantiated one, which is not closed (LSA:23877-23890)
		Result.bFunctionValue = true;
		SetNotType(Result, "function identifier");
		return;
	}
	AnalyzeValueTypeTypes(Context, Scope, Signature.PositiveType, "function identifier", Result);
}

// As CreateContextString (LSA:14338-14353) for an expression of Scope. False if not handled.
static bool CreateContextString(const TQueryHandle<FScope>& Scope, uLang::CUTF8String& OutContext)
{
	for (TQueryHandle<FScope> Around = Scope; !Around.Identity.IsZero(); Around = Around.Get()->Parent)
	{
		const EScopeKind ScopeKind = Around.Get()->Kind;
		if (ScopeKind == EScopeKind::Enumeration)
		{
			// TODO: no type expression is written in one
			return false;
		}
		if (ScopeKind != EScopeKind::ModulePart && ScopeKind != EScopeKind::Class && ScopeKind != EScopeKind::Function)
		{
			continue;
		}
		const char* Kind = ScopeKind == EScopeKind::ModulePart ? "module" : ScopeKind == EScopeKind::Class ? "class" : "function";
		OutContext = uLang::CUTF8String("\nUsed inside %s %s.\n", Kind, GetScopePath(Around).AsCString());
		return true;
	}
	OutContext = uLang::CUTF8String();
	return true;
}

bool ReportUnknownName(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FScope>& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier,
	FLookupNameFunction LookupNameFunction, FGlitchList& Glitches)
{
	const uLang::CUTF8String Name(Identifier._Symbol.GetText());
	if (Identifier.HasAttributes() || IsReservedOperatorName(Context, Identifier) || !HasVstNode(Identifier))
	{
		// TODO: attributes on the identifier (MaybeAppendAttributesNotAllowedError), the name of a reserved operator
		// (LSA:14442-14450), and a name with no place
		return false;
	}

	// Where there is a `Self` the extension fields of the name are looked up too (LSA:14949-14954): asked for wherever the
	// name is, which finds no fewer
	if (!FoundNothing(LookupNameFunction(Context, Scope, MakeExtensionFieldOpName(Identifier._Symbol.GetText()), FQualifier())))
	{
		// TODO: an extension field of the name, or a lookup of it that is not handled
		return false;
	}

	uLang::CUTF8String ContextString;
	uLang::CUTF8String Message;
	if (!CreateContextString(Scope, ContextString) || !GetUnknownIdentifierMessage(Context, Project, Scope, GetUploadedAtFNVersion(*Scope.Get()), Name, ContextString, Message))
	{
		return false;
	}
	ReportGlitch(Glitches, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_UnknownIdentifier, Message);
	return true;
}

// As the unknown identifier of AnalyzeIdentifier (LSA:14959-15019) for Identifier, a plain name that no scope has
static void AnalyzeUnknownIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier, FTypeExpression& Result)
{
	const uLang::CUTF8String Name(Identifier._Symbol.GetText());
	const FTypeExpressionWords& Words = *Context.GetQueryData<FTypeExpressionWords>();

	// Below the version `local` is looked up as any name
	const bool bReserved = Words.ReservedNames.Contains(Name)
		&& !(Name == Words.LocalName && Scope.Scope.Get()->Package.Get()->EffectiveVerseVersion < Words.LocalVersion);
	if (Identifier.HasAttributes() || bReserved || (!Identifier._bAllowReservedOperators && IsReservedOperatorSymbol(Words.Operators, Identifier._Symbol.GetText())))
	{
		// TODO: a name AnalyzeIdentifier takes before any lookup: an innate macro that is not called as one,
		// ErrSemantic_Unimplemented (LSA:14698-14735), `super` and `local` (LSA:14843-14917) and the name of a reserved
		// operator (LSA:14442-14450): with macro calls and the bodies of functions. Attributes on the identifier
		// (MaybeAppendAttributesNotAllowedError).
		return;
	}
	uLang::CUTF8String ContextString;
	uLang::CUTF8String Message;
	if (!CreateContextString(Scope.Scope, ContextString) || !HasVstNode(Identifier)
		|| !GetUnknownIdentifierMessage(Context, Project, Scope.Scope, GetUploadedAtFNVersion(*Scope.Scope.Get()), Name, ContextString, Message))
	{
		return;
	}
	ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_UnknownIdentifier, Message);
	SetUnknownType(Context, Result);
}

// As the definitions of AnalyzeIdentifier that are two or more and none of them accessible (LSA:15040-15071), for
// Identifier, a name with no context and no qualifier
static void AnalyzeInaccessibleIdentifier(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier, FTypeExpression& Result)
{
	if (!HasVstNode(Identifier))
	{
		return;
	}

	// As CScope::GetScopePath with its default separator, and the name of the module the scope is in
	const uLang::CUTF8String ScopePathWithSlashes = GetScopePath(Scope.Scope);
	uLang::CUTF8StringBuilder ScopePath;
	for (const char* Char = ScopePathWithSlashes.AsCString(); *Char != 0; ++Char)
	{
		if (*Char != '/')
		{
			ScopePath.Append(*Char);
		}
		else if (ScopePath.IsFilled())
		{
			ScopePath.Append('.');
		}
	}
	TQueryHandle<FScope> ModuleScope = Scope.Scope;
	while (!ModuleScope.Identity.IsZero() && ModuleScope.Get()->Module.Identity.IsZero())
	{
		ModuleScope = ModuleScope.Get()->Parent;
	}
	uLang::CUTF8String ModuleName("<none>");
	if (!ModuleScope.Identity.IsZero())
	{
		const uLang::CUTF8String& ModulePath = ModuleScope.Get()->Module.Get()->Path;
		ModuleName = uLang::CUTF8String(ModulePath.AsCString() + GetParentModulePath(ModulePath).ByteLen() + 1);
	}

	ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Inaccessible,
		uLang::CUTF8String("All references to `%s` are inaccessible from context `%s` in module `%s`.", uLang::CUTF8String(Identifier._Symbol.GetText()).AsCString(),
			ScopePath.AsCString(), ModuleName.AsCString()));
	SetUnknownType(Context, Result);
}

// As AnalyzeIdentifier of Identifier, a name with no context and with a qualifier, that nothing is found of
// (LSA:14468-14476, 14949-15019). The qualifier is an error, with the glitches of a path or of a name that is no scope, or
// with what its own analysis as an identifier reports of a name nothing is found of; or it is a scope that has no
// definition of the name, which is then unknown as a name with no qualifier is. The identifier is an error.
static void AnalyzeQualifiedUnknownIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope,
	const VerseInc::CExprIdentifierUnresolved& Identifier, FTypeExpression& Result)
{
	const VerseInc::CExpressionBase& QualifierNode = *Identifier.Qualifier();
	const VerseInc::CExprIdentifierUnresolved* QualifierName =
		QualifierNode.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved ? &static_cast<const VerseInc::CExprIdentifierUnresolved&>(QualifierNode) : nullptr;
	if (QualifierName == nullptr && QualifierNode.GetNodeType() != VerseInc::EAstNodeType::Literal_Path)
	{
		// TODO: any other expression as the qualifier (AnalyzeQualifier)
		return;
	}
	if (QualifierName != nullptr && (QualifierName->Qualifier() || QualifierName->Context() || IsNameTakenBeforeLookup(Context, *QualifierName)))
	{
		// TODO: a qualifier that has a qualifier or a dot of its own, and a name AnalyzeIdentifier takes before any lookup,
		// as `super` and `local`
		return;
	}

	FGlitchList Glitches;
	if (QualifierName != nullptr && FoundNothing(LookupIdentifier(Context, Scope.Scope, *QualifierName)))
	{
		if (!ReportUnknownName(Context, Project, Scope.Scope, *QualifierName, &LookupName, Glitches))
		{
			return;
		}
	}
	else
	{
		const FAnalyzedQualifier Qualifier = AnalyzeQualifier(Context, Scope.Scope, QualifierNode, &LookupName, &Glitches);
		if (Qualifier.Kind != EIdentifierLookupKind::Scope)
		{
			return;
		}
		if (!Qualifier.Qualifier.IsUnspecified())
		{
			if (IsNameTakenBeforeLookup(Context, Identifier) || !ReportUnknownName(Context, Project, Scope.Scope, Identifier, &LookupName, Glitches))
			{
				return;
			}
		}
		else if (Glitches.Glitches.IsEmpty())
		{
			// TODO: a qualifier that is an error of which AnalyzeQualifier reports nothing: a definition that is not
			// accessible (3593) and an alias of no module
			return;
		}
	}
	if (Scope.Glitches != nullptr)
	{
		Scope.Glitches->Glitches.Append(MoveTemp(Glitches.Glitches));
	}
	SetUnknownType(Context, Result);
}

// As ResolveIdentifierToDefinitions (LSA:12951-13187) of Identifier, a name with no context that means FoundDefinitions,
// two or more, where a type is expected. OutDefinition: the one it then means; null where the identifier is an error,
// which Result has. False if not handled.
static bool ResolveTypeIdentifierToDefinitions(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope,
	const VerseInc::CExprIdentifierUnresolved& Identifier, TConstArrayView<TQueryHandle<FDefinition>> FoundDefinitions, TQueryHandle<FDefinition>& OutDefinition, FTypeExpression& Result)
{
	OutDefinition = TQueryHandle<FDefinition>();
	if (Identifier._bAllowUnrestrictedAccess || !HasVstNode(Identifier))
	{
		// TODO: an identifier the desugarer made
		return false;
	}

	TArray<TQueryHandle<FDefinition>> Definitions(FoundDefinitions);
	TArray<EDefinitionKind> Kinds;
	if (!GetSeveralDefinitionKinds(Context, Definitions, Kinds, true))
	{
		// TODO: a parameter whose name a scope around its function has too, a local, and a definition whose kind is not
		// stated (GetDefinitionKind)
		return false;
	}
	if (Definitions.ContainsByPredicate([](const TQueryHandle<FDefinition>& Definition) { return IsFunctionMember(*Definition.Get()); })
		&& (HasAliasAmongTypes(Kinds) || Algo::CountIf(Kinds, &IsTypeDefinitionKind) < 2))
	{
		// TODO: a type variable of a `where` beside an alias, whose types are compared, and one that is the one type
		return false;
	}

	// What the rings of types have as what the expression names: the name means none but one of them
	const TArray<int32> Candidates = GetTypeNameCandidates(Kinds);
	const auto IsCandidate = [&](const TQueryHandle<FDefinition>& Definition)
	{
		return Candidates.ContainsByPredicate([&](int32 Candidate) { return FoundDefinitions[Candidate] == Definition; });
	};
	if (HasAliasAmongTypes(Kinds))
	{
		// The type of each
		TArray<TQueryHandle<FType>> NormalTypes;
		for (int32 Index = 0; Index < Definitions.Num(); ++Index)
		{
			TQueryHandle<FType>& NormalType = NormalTypes.AddDefaulted_GetRef();
			if (!IsTypeDefinitionKind(Kinds[Index]))
			{
				continue;
			}
			const FDefinition& Definition = *Definitions[Index].Get();
			if (IsBuiltIn(Definition))
			{
				// TODO: a built-in class, whose type no query makes from its definition
				const TQueryHandle<FType>& AliasType = Definition.BuiltIn.Get()->AliasType;
				NormalType = AliasType.IsNullOrEmpty() ? TQueryHandle<FType>() : GetNormalType(AliasType);
			}
			else if (IsSourceMember(Definition) && GetRingUse(Context, Project, Scope, Definitions[Index]) == ERingUse::None)
			{
				// TODO: a type of a ring of types, and a type that is not handled (DeclaredTypeQuery)
				const FDeclaredType& Declared = *Context.Execute(DeclaredTypeQuery, Project, Definitions[Index]).Get();
				NormalType = Declared.Kind == ETypeExpressionKind::IsType ? GetNormalType(Declared.PositiveType) : TQueryHandle<FType>();
			}
			if (NormalType.IsNullOrEmpty())
			{
				return false;
			}
		}
		if (!RemoveAliasesOfSameType(Context, Definitions, Kinds, NormalTypes))
		{
			return false;
		}
	}
	if (Definitions.Num() == 1)
	{
		OutDefinition = Definitions[0];
		return IsCandidate(OutDefinition);
	}

	int32 TypeDefinition = INDEX_NONE;
	int32 NumberOfTypeDefinitions = 0;
	bool bAreAllDefinitionsFunctions = true; // Small lie, one type is ok
	for (int32 Index = 0; Index < Kinds.Num(); ++Index)
	{
		if (IsTypeDefinitionKind(Kinds[Index]))
		{
			// If multiple types with the same name is defined, then we keep the first
			if (TypeDefinition == INDEX_NONE)
			{
				TypeDefinition = Index;
			}
			++NumberOfTypeDefinitions;
		}
		else if (Kinds[Index] != EDefinitionKind::Function)
		{
			bAreAllDefinitionsFunctions = false;
		}
	}

	const uLang::CUTF8String Name(Identifier._Symbol.GetText());
	if (NumberOfTypeDefinitions > 1)
	{
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_AmbiguousIdentifier,
			uLang::CUTF8String(NumberOfTypeDefinitions == Definitions.Num() ? "Identifier %s could be one of many types: %s" : "Identifier %s could be either type or function: %s",
				Name.AsCString(), FormatDefinitionPairs(Definitions, "or ").AsCString()));
		SetUnknownType(Context, Result);
		return true;
	}
	if (!bAreAllDefinitionsFunctions)
	{
		// If only one isn't a module, use that one
		int32 PreferredDefinition = INDEX_NONE;
		int32 NonModule = 0;
		for (int32 Index = 0; Index < Definitions.Num() && NonModule < 2; ++Index)
		{
			if (Kinds[Index] != EDefinitionKind::Module)
			{
				++NonModule;
				PreferredDefinition = Index;
			}
		}
		if (NonModule == 1 && !IsCandidate(Definitions[PreferredDefinition]))
		{
			// TODO: the one that is no module where an alias was dropped
			return false;
		}

		// Is there some ambiguity?
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_AmbiguousIdentifier,
			uLang::CUTF8String("Ambiguous identifier; could be %s", FormatDefinitionPairs(Definitions, "or ").AsCString()));
		if (NonModule == 1)
		{
			OutDefinition = Definitions[PreferredDefinition];
			return true;
		}
		SetUnknownType(Context, Result);
		return true;
	}

	if (TypeDefinition != INDEX_NONE)
	{
		// A type among functions means the type
		uLang::CUTF8String Message;
		if (!IsCandidate(Definitions[TypeDefinition]) || !GetTypeAmongFunctionsMessage(Context, Project, Scope.Scope, Definitions, Definitions[TypeDefinition], Kinds[TypeDefinition], Message))
		{
			return false;
		}
		if (!Message.IsEmpty())
		{
			ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_AmbiguousIdentifier, MoveTemp(Message));
		}
		OutDefinition = Definitions[TypeDefinition];
		return true;
	}

	// TODO: functions alone: ErrSemantic_Unimplemented, "Referencing an overloaded function without immediately calling
	// it" (LSA:13047-13069)
	return false;
}

namespace
{
// What a name is among the functions of the body the root is written in
enum class EBodyFunctionUse : uint8
{
	// None of them
	None,

	// OutFunction, and nothing else
	Function,

	NotHandled,
};

EBodyFunctionUse FindBodyFunction(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier, TQueryHandle<FDefinition>& OutFunction)
{
	if (Scope.BodyFunctions == nullptr)
	{
		return EBodyFunctionUse::None;
	}
	const uLang::CUTF8StringView Name = Identifier._Symbol.GetText();
	const TArray<TQueryHandle<FDefinition>> Named = Scope.BodyFunctions->FilterByPredicate([&Name](const TQueryHandle<FDefinition>& Function) { return Function.Get()->Name.ToStringView() == Name; });
	if (Named.IsEmpty())
	{
		return EBodyFunctionUse::None;
	}
	if (Named.Num() != 1 || Identifier.Context() || Identifier.Qualifier() || !FoundNothing(LookupIdentifier(Context, Scope.Scope, Identifier)))
	{
		// TODO: overloads written in the body; a name with a qualifier or a context; and a name that a scope around the
		// body has too, a definition the function of the body shadows (ErrSemantic_AmbiguousDefinition)
		return EBodyFunctionUse::NotHandled;
	}
	OutFunction = Named[0];
	return EBodyFunctionUse::Function;
}
} // namespace

// As the TypeAlias case of AnalyzeIdentifier and MaybeFunctionTypes of the legacy compiler
static void AnalyzeTypeIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprIdentifierUnresolved& Identifier, FTypeExpression& Result)
{
	// The word of a built-in macro, before any lookup
	AnalyzeMacroWordInTypePosition(Context, Scope, Identifier, Result);
	if (Result.Kind != ETypeExpressionKind::NotHandled)
	{
		return;
	}

	const FTypeExpressionWords& Words = *Context.GetQueryData<FTypeExpressionWords>();
	if (!Identifier.Context() && Words.SelfName.ToStringView() == Identifier._Symbol.GetText())
	{
		// Before any lookup
		AnalyzeSelf(Context, Scope, Identifier, Result);
		return;
	}

	if (!Identifier.Context() && Words.LocalName.ToStringView() == Identifier._Symbol.GetText() && Scope.Scope.Get()->Package.Get()->EffectiveVerseVersion >= Words.LocalVersion)
	{
		// As the `local` case of AnalyzeIdentifier where the name is no qualifier (LSA:14895-14910), before any lookup: an error
		if (Identifier.Qualifier() || Identifier.HasAttributes() || Scope.bAttribute || !HasVstNode(Identifier))
		{
			// TODO: with a qualifier, which is analyzed first, with attributes (MaybeAppendAttributesNotAllowedError), and
			// in an attribute
			return;
		}
		if (HasFunction(Scope.Scope))
		{
			ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_LocalMustBeUsedAsQualifier);
		}
		else
		{
			// TODO: in a block of a class too (_ClassBlockClause): no query analyzes one
			ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_InvalidQualifier,
				uLang::CUTF8String("You can only use (%s:) in a function.", Words.LocalName.AsCString()));
		}
		SetUnknownType(Context, Result);
		return;
	}

	if (GetOverriddenMembers(Context, Scope.Scope, Identifier) != EOverriddenMembers::None)
	{
		AnalyzeOverriddenMemberIdentifier(Context, Project, Scope, Identifier);
		return;
	}

	TQueryHandle<FDefinition> BodyFunction;
	if (FindBodyFunction(Context, Scope, Identifier, BodyFunction) != EBodyFunctionUse::None)
	{
		// TODO: a function written in the body the root is in, which is no type (ErrSemantic_ExpectedType)
		return;
	}

	const FIdentifierLookup Lookup = LookupIdentifier(Context, Scope.Scope, Identifier);
	if (Lookup.Kind != EIdentifierLookupKind::Scope)
	{
		// TODO: a qualifier or a context that is not handled, and a name used where the lookup from the scope is not handled
		// (LookupIdentifier)
		return;
	}
	if (!Identifier.Context() && HasSelf(Scope.Scope) && IsTooLongSymbol(MakeExtensionFieldOpName(Identifier._Symbol.GetText())))
	{
		// As VerifyAddSymbol of the extension field name, which is looked up where there is a `Self` (LSA:14950-14953)
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_TooLongIdentifier);
	}

	// TODO: attributes on the identifier are an error (MaybeAppendAttributesNotAllowedError, LSA:11568-11571), on the name of an
	// attribute too, as `X<a<b>>`

	FResolvedIdentifier Resolved = Lookup.Resolved;
	if (Resolved.Kind == EResolvedKind::MoreThanOne && !Identifier.Context())
	{
		TQueryHandle<FDefinition> Definition;
		if (!ResolveTypeIdentifierToDefinitions(Context, Project, Scope, Identifier, Resolved.Definitions, Definition, Result) || Definition.Identity.IsZero())
		{
			return;
		}
		Resolved.Kind = EResolvedKind::Definition;
		Resolved.Definition = Definition;
	}
	if (Resolved.Kind == EResolvedKind::Nothing && !Identifier.Context() && !Identifier.Qualifier())
	{
		AnalyzeUnknownIdentifier(Context, Project, Scope, Identifier, Result);
		return;
	}
	if (Resolved.Kind == EResolvedKind::NotAccessible && !Identifier.Context() && !Identifier.Qualifier())
	{
		AnalyzeInaccessibleIdentifier(Context, Scope, Identifier, Result);
		return;
	}
	if (Resolved.Kind == EResolvedKind::Nothing && !Identifier.Context() && Identifier.Qualifier())
	{
		AnalyzeQualifiedUnknownIdentifier(Context, Project, Scope, Identifier, Result);
		return;
	}
	if (Resolved.Kind != EResolvedKind::Definition)
	{
		// TODO: nothing after a qualifier or a context: ErrSemantic_UnknownIdentifier, "Unknown member" (LSA:14690-14696).
		// More than one definition after a context. None of the members of a context accessible (LSA:14602-14617).
		return;
	}
	if (!RequireUsableIdentifier(Scope, Identifier, Resolved.Definition))
	{
		return;
	}
	Result.Definition = Resolved.Definition;

	const FDefinition& Definition = *Resolved.Definition.Get();
	const bool bValue = IsModule(Definition) || (IsFunctionMember(Definition) && GetFunctionMemberState(Scope.Function, Resolved.Definition).TypeVariable == nullptr)
		|| (IsSourceMember(Definition) && DefinesNoType(Definition.Kind));
	if (bValue && Identifier.HasAttributes())
	{
		// TODO: attributes on an identifier that means a value, which are an error where they are on one that means a type
		// too (MaybeAppendAttributesNotAllowedError)
		return;
	}
	if (Identifier.HasAttributes() && !Scope.bSuperType && !Scope.bAttribute)
	{
		if (!HasVstNode(Identifier))
		{
			return;
		}

		// As MaybeAppendAttributesNotAllowedError of the Class, Enumeration, Union, TypeAlias and TypeVariable cases of
		// ResolveIdentifierToDefinition (LSA:13778, 13805, 13815, 14092, 14117): the attributes are not analyzed.
		// The attributes of a super type are taken off it before it is analyzed (LSA:6245-6247).
		// TODO: a name under a super type, and the name of an attribute
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_AttributeNotAllowed,
			uLang::CUTF8String("Attributes are not allowed on %s expressions.", uLang::CUTF8String(Identifier._Symbol.GetText()).AsCString()));
	}
	if (IsSourceMember(Definition) && !IsLocal(Definition) && Definition.Scope.Get()->Kind == EScopeKind::Class)
	{
		// As CDefinition::IsInstanceMember
		ReportInstanceMemberUse(Context, Scope, Identifier, Definition.Name);
	}
	if (IsFunctionMember(Definition))
	{
		// A definition of a function whose signature the expression is in: what it is, the analysis of that signature knows
		const FFunctionMemberState MemberState = GetFunctionMemberState(Scope.Function, Resolved.Definition);
		FFunctionTypeVariable* TypeVariable = MemberState.TypeVariable;
		if (TypeVariable == nullptr)
		{
			if (MemberState.Analysis == EFunctionMemberAnalysis::NotAnalyzed)
			{
				// TODO: a parameter of a function whose signature the expression is not in, as the type of a local of its
				// body: data, which is no type (ErrSemantic_ExpectedType). And a type variable of a function with no state
				// here, as that of a parametric type in a method of its class. Waits for the state of a function in a body.
				return;
			}
			if (MemberState.Analysis == EFunctionMemberAnalysis::BeforeType)
			{
				if (!HasVstNode(Identifier))
				{
					return;
				}

				// A parameter whose type is not analyzed yet is data with no type, an explicit type parameter too: a use in
				// its own type or in that of a parameter before it is an error, as the task of the Data case finds it with no
				// type (LSA:14077-14083) before the signature is analyzed to the end
				ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Can't access a data definition's value from a preceding expression.");
				MemberState.Function->EarlyUses.Add(&Identifier);
				SetUnknownType(Context, Result);
				return;
			}

			// A parameter whose type is analyzed is data: as the Data case of ResolveIdentifierToDefinition, which reports
			// nothing of a parameter of the function the expression is in, and MaybeFunctionTypes
			AnalyzeValueTypeTypes(Context, Scope, MemberState.DataType, Definition.Name.AsCString(), Result);
			return;
		}

		if (!TypeVariable->NegativeType.Identity.IsZero())
		{
			// As MaybeFunctionTypes: the variable's type, `type(t, t)`, is constrained to `type`. While the bound of `t` is not known
			// that constrains the bound to `type(false, any)` (the Type case of MatchImpl), which flows into the negative bound
			// (MergeNegativeChild).
			const TQueryHandle<FType> FalseType = Context.Execute(GlobalTypeQuery, ETypeKind::False);
			const TQueryHandle<FType> AnyType = Context.Execute(GlobalTypeQuery, ETypeKind::Any);
			const TQueryHandle<FType> TypeType = Context.Execute(TypeTypeQuery, FalseType, AnyType, Verse::ETypeConstraintFlags::None);
			FTypeRelationContext Relation{Context, Project, GetUploadedAtFNVersion(*Scope.Scope.Get()), Scope.Function};
			const TQueryHandle<FType> NegativeType = Meet(Relation, TypeVariable->NegativeType, TypeType);
			if (NegativeType.Identity.IsZero())
			{
				// TODO: what Meet does not handle
				return;
			}
			TypeVariable->NegativeType = NegativeType;
		}

		// As CExprIdentifierTypeVariable::GetResultType: the type type of the variable alone
		Result.Kind = ETypeExpressionKind::IsType;
		Result.NegativeType = TypeVariable->Variable;
		Result.PositiveType = TypeVariable->Variable;
		return;
	}

	if (IsSourceMember(Definition))
	{
		if (Definition.Kind == EDeclarationKind::Data)
		{
			AnalyzeDataIdentifier(Context, Project, Scope, Identifier, Resolved.Definition, Result);
			return;
		}
		if (Definition.Kind == EDeclarationKind::UnionVariant)
		{
			AnalyzeUnionVariantIdentifier(Context, Project, Scope, Resolved.Definition, Result);
			return;
		}
		const ERingUse RingUse = GetRingUse(Context, Project, Scope, Resolved.Definition);
		if (RingUse == ERingUse::HasData || RingUse == ERingUse::ThroughBody)
		{
			// TODO: a ring that has data, where the use the legacy compiler makes an error of is the one its order of work
			// comes to first (GetDataUse). And a ring through the body of a function with no return type: the legacy compiler
			// analyzes the body where the function is first used (StrongConnectFunctionVertex, LSA:24834). If that is in the
			// type task of a definition of the ring, a use of that definition under the body is this error (LSA:14099-14108,
			// 23816-23826); if not, the function is used in its own body, where it is not generalized, and an argument of it
			// is ErrSemantic_IncompatibleArgument.
			return;
		}
		if (RingUse == ERingUse::Closes)
		{
			if (Definition.Kind == EDeclarationKind::Function)
			{
				// A function that is not called, as Instantiate with no function type in the Function case of
				// ResolveIdentifierToDefinition (LSA:13851-13861)
				if (!ReportSignatureDependsOnItself(Scope, Definition))
				{
					return;
				}
			}
			else
			{
				if (!HasVstNode(Identifier))
				{
					return;
				}

				// As !TypeAlias->IsInitialized() in the TypeAlias case of AnalyzeIdentifier (LSA:14099-14108)
				ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
					uLang::CUTF8String("The type of type alias `%s` depends on itself.", Definition.Name.AsCString()));
			}

			// The identifier is an error
			SetUnknownType(Context, Result);
			return;
		}

		if (Definition.Kind == EDeclarationKind::Enumerator)
		{
			// As a CExprEnumLiteral, whose type is the enumeration
			SetNotType(Result, "enumerator");
			return;
		}
		if (Definition.Kind == EDeclarationKind::UnionVariant)
		{
			// Not reached: a variant is no definition of a ring
			return;
		}
		if (Definition.Kind == EDeclarationKind::Function)
		{
			AnalyzeFunctionIdentifier(Context, Project, Scope, Identifier, Resolved.Definition, Result);
			return;
		}
		if (Definition.Kind == EDeclarationKind::Import)
		{
			// As the ModuleAlias case of ResolveIdentifierToDefinition (LSA:14149-14174): the error leaves the identifier what
			// it is, a value of the type of the module the alias names
			if (Context.Execute(ModuleAliasQuery, Resolved.Definition).Get()->Kind != EModuleReferenceKind::Module || !HasVstNode(Identifier))
			{
				// TODO: an alias that is not handled, and an alias of no module, whose type is the unknown type
				return;
			}
			ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Unexpected module alias.");
			SetNotType(Result, "module alias identifier");
			return;
		}
		check(!DefinesNoType(Definition.Kind));

		// As the Class, Enumeration, Union and TypeAlias cases of AnalyzeIdentifier: the type type of the definition
		const FDeclaredType& Declared = *Context.Execute(DeclaredTypeQuery, Project, Resolved.Definition).Get();
		if (Declared.Kind != ETypeExpressionKind::IsType)
		{
			// TODO: a type variable, and a type definition that is not handled
			return;
		}

		// TODO: an attribute class where no attribute is expected (ErrSemantic_IncorrectUseOfAttributeType)
		Result.Kind = ETypeExpressionKind::IsType;
		Result.NegativeType = Declared.NegativeType;
		Result.PositiveType = Declared.PositiveType;
		return;
	}
	if (!IsBuiltIn(Definition))
	{
		// As the Module case of ResolveIdentifierToDefinition (LSA:14133-14148): the error leaves the identifier what it is,
		// a value of the module's type
		if (!HasVstNode(Identifier))
		{
			return;
		}
		ReportGlitch(Scope, Identifier, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Unexpected module.");
		SetNotType(Result, "module identifier");
		return;
	}

	const FBuiltInDefinition& BuiltIn = *Definition.BuiltIn.Get();
	if (BuiltIn.Kind != EDefinitionKind::TypeAlias)
	{
		// TODO: a built-in class. Each is an attribute class: a type (CClass::GetTypeType), but not of data or of an element (ValidateNonAttributeType)
		// TODO: with it, an attribute that is a value of such a class, as data typed `predicts`, is not handled (AnalyzeTypeAttribute, AttributeValidationQueries.cpp)
		return;
	}
	// A built-in alias has one type for both (CTypeAlias::InitType in CreateGlobalTypeAlias).
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = BuiltIn.AliasType;
	Result.PositiveType = BuiltIn.AliasType;
}

FTypeExpression MakeArrayTypeFormer(IQueryContext& Context, const FTypeExpression& Element)
{
	FTypeExpression Result;
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(ArrayTypeQuery, Element.NegativeType);
	Result.PositiveType = Context.Execute(ArrayTypeQuery, Element.PositiveType);
	return Result;
}

FTypeExpression MakeGeneratorTypeFormer(IQueryContext& Context, const FTypeExpression& Element)
{
	FTypeExpression Result;
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(GeneratorTypeQuery, Element.NegativeType);
	Result.PositiveType = Context.Execute(GeneratorTypeQuery, Element.PositiveType);
	return Result;
}

FTypeExpression MakeMapTypeFormer(IQueryContext& Context, const FTypeExpression& Key, const FTypeExpression& Value)
{
	FTypeExpression Result;
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(MapTypeQuery, Key.NegativeType, Value.NegativeType, false);
	Result.PositiveType = Context.Execute(MapTypeQuery, Key.PositiveType, Value.PositiveType, false);
	return Result;
}

FTypeExpression MakeOptionTypeFormer(IQueryContext& Context, const FTypeExpression& Value)
{
	FTypeExpression Result;
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(OptionTypeQuery, Value.NegativeType);
	Result.PositiveType = Context.Execute(OptionTypeQuery, Value.PositiveType);
	return Result;
}

TArray<const VerseInc::CExpressionBase*> GetTupleTypeElements(const VerseInc::CExprInvocation& Invocation)
{
	// One element, or a tuple of them
	TArray<const VerseInc::CExpressionBase*> ElementNodes;
	const VerseInc::CExpressionBase& Argument = *Invocation.GetArgument();
	if (Argument.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(Argument).GetSubExprs())
		{
			ElementNodes.Add(SubExpr.Get());
		}
	}
	else
	{
		ElementNodes.Add(&Argument);
	}
	return ElementNodes;
}

FTypeExpression MakeTupleType(IQueryContext& Context, TConstArrayView<FTypeExpression> Elements)
{
	FTypeList NegativeTypes;
	FTypeList PositiveTypes;
	for (const FTypeExpression& Element : Elements)
	{
		NegativeTypes.Types.Add(Element.NegativeType);
		PositiveTypes.Types.Add(Element.PositiveType);
	}

	FTypeExpression Result;
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(TupleTypeQuery, MoveTemp(NegativeTypes), Elements.Num());
	Result.PositiveType = Context.Execute(TupleTypeQuery, MoveTemp(PositiveTypes), Elements.Num());
	return Result;
}

FTypeExpression MakeArrow(IQueryContext& Context, const FTypeExpression& Domain, const FTypeExpression& Range)
{
	const FEffectSet Effects = Context.Execute(BuiltInTableQuery).Get()->EffectSets.FunctionDefault;
	FTypeExpression Result;
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(FunctionTypeQuery, Domain.PositiveType, Range.NegativeType, Effects, FTypeVariableList(), false, false);
	Result.PositiveType = Context.Execute(FunctionTypeQuery, Domain.NegativeType, Range.PositiveType, Effects, FTypeVariableList(), false, false);
	return Result;
}

FTypeExpression MakeSubtype(IQueryContext& Context, Verse::ETypeConstraintFlags ConstraintFlags, const FTypeExpression& Inner)
{
	const TQueryHandle<FType> FalseType = Context.Execute(GlobalTypeQuery, ETypeKind::False);
	FTypeExpression Result;
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Context.Execute(TypeTypeQuery, FalseType, Inner.NegativeType, ConstraintFlags);
	Result.PositiveType = Context.Execute(TypeTypeQuery, FalseType, Inner.PositiveType, ConstraintFlags);
	return Result;
}

// As GetConstraintTypeAsCString of a subtype
static const char* GetSubtypeKeyword(Verse::ETypeConstraintFlags ConstraintFlags)
{
	const bool bConcrete = EnumHasAnyFlags(ConstraintFlags, Verse::ETypeConstraintFlags::Concrete);
	if (EnumHasAnyFlags(ConstraintFlags, Verse::ETypeConstraintFlags::Castable))
	{
		return bConcrete ? "castable_concrete_subtype" : "castable_subtype";
	}
	return bConcrete ? "concrete_subtype" : "subtype";
}

uLang::CUTF8String GetSubtypeErrorDesc(Verse::ETypeConstraintFlags ConstraintFlags)
{
	return uLang::CUTF8String("%s(..)", GetSubtypeKeyword(ConstraintFlags));
}

// As SemanticTypeUtils::StripTypeVariables of NormalType, a type variable: what it is bounded by. Null where a bound is
// of a variable whose bounds are not known.
static TQueryHandle<FType> StripKnownTypeVariables(IQueryContext& Context, FFunctionState* Function, const TQueryHandle<FType>& NormalType)
{
	TQueryHandle<FType> I = NormalType;
	TArray<TQueryHandle<FType>, TInlineAllocator<4>> VisitedTypeVariables;
	while (true)
	{
		if (FindUnknownBound(Function, I) != nullptr)
		{
			return TQueryHandle<FType>();
		}
		const FTypeVariableType* TypeVariable = I.Get()->As<FTypeVariableType>();
		if (TypeVariable == nullptr)
		{
			return I;
		}
		if (VisitedTypeVariables.Contains(I))
		{
			return Context.Execute(GlobalTypeQuery, ETypeKind::Any);
		}
		VisitedTypeVariables.Add(I);
		const TQueryHandle<FType> BoundType = GetNormalType(TypeVariable->PositiveType);
		const FTypeType* TypeType = BoundType.Get()->As<FTypeType>();
		if (TypeType == nullptr)
		{
			return BoundType;
		}
		I = GetNormalType(TypeType->PositiveType);
	}
}

void ReportSubtypeArgument(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Argument, Verse::ETypeConstraintFlags ConstraintFlags,
	const TQueryHandle<FType>& NegativeType, const TQueryHandle<FType>& StrippedType)
{
	// As IsValidCastableSubtypeArgument and IsValidConcreteSubtypeArgument, of what is no error. The type is made anyway.
	const bool bCastable = EnumHasAnyFlags(ConstraintFlags, Verse::ETypeConstraintFlags::Castable);
	const bool bConcrete = EnumHasAnyFlags(ConstraintFlags, Verse::ETypeConstraintFlags::Concrete);
	if ((!bCastable && !bConcrete) || FindUnknownBound(Scope.Function, NegativeType) != nullptr)
	{
		return;
	}

	// A type variable is what it is bounded by (StripTypeVariables), an error included
	const TQueryHandle<FType> NormalHandle = GetNormalType(NegativeType);
	const FType& NormalType = *NormalHandle.Get();
	const bool bVariable = NormalType.Kind == ETypeKind::Variable;
	const TQueryHandle<FType> Stripped = !bVariable || !StrippedType.IsNullOrEmpty() ? StrippedType : StripKnownTypeVariables(Context, Scope.Function, NormalHandle);
	if (bVariable && Stripped.IsNullOrEmpty())
	{
		// TODO: a type variable bounded by one of a signature that is being analyzed (StripTypeVariables)
	}
	else if (const ETypeKind Kind = bVariable ? Stripped.Get()->Kind : NormalType.Kind; bVariable || Kind != ETypeKind::Unknown)
	{
		const bool bClass = Kind == ETypeKind::Class || Kind == ETypeKind::Any || Kind == ETypeKind::False;
		if (bCastable && !bClass)
		{
			ReportGlitch(Scope, Argument, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
				uLang::CUTF8String("castable_subtype argument `%s` must be a class or interface type.", AsCode(Context, NormalType).AsCString()));
		}
		if (bConcrete && !bClass && Kind != ETypeKind::Comparable)
		{
			ReportGlitch(Scope, Argument, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
				uLang::CUTF8String("concrete_subtype argument `%s` must be a class or interface type.", AsCode(Context, NormalType).AsCString()));
		}
	}
}

void ReportTypeFormerBrackets(const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, ETypeFormerCall TypeFormer)
{
	if (Invocation._CallsiteBracketStyle != VerseInc::CExprInvocation::EBracketingStyle::SquareBrackets)
	{
		return;
	}

	switch (TypeFormer)
	{
	case ETypeFormerCall::Tuple:
		ReportGlitch(Scope, Invocation, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleFailure, "Tuple type uses round brackets / parentheses `tuple(..)` rather than square `[]` or curly `{}` brackets.");
		break;
	case ETypeFormerCall::Subtype:
	case ETypeFormerCall::CastableSubtype:
	case ETypeFormerCall::ConcreteSubtype:
	case ETypeFormerCall::CastableConcreteSubtype:
	{
		const char* Keyword = GetSubtypeKeyword(GetSubtypeConstraints(TypeFormer));
		ReportGlitch(Scope, Invocation, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleFailure,
			uLang::CUTF8String("`%s` uses round brackets / parentheses `%s(..)` rather than square or curly brackets.", Keyword, Keyword));
		break;
	}
	case ETypeFormerCall::Generator:
		ReportGlitch(Scope, Invocation, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleFailure, "`generator` uses round brackets / parentheses `generator(..)` rather than square or curly brackets.");
		break;
	case ETypeFormerCall::None:
	case ETypeFormerCall::NotHandled:
	default:
		checkNoEntry();
		break;
	}
}

Verse::ETypeConstraintFlags GetSubtypeConstraints(ETypeFormerCall TypeFormer)
{
	switch (TypeFormer)
	{
	case ETypeFormerCall::CastableSubtype:
		return Verse::ETypeConstraintFlags::Castable;
	case ETypeFormerCall::ConcreteSubtype:
		return Verse::ETypeConstraintFlags::Concrete;
	case ETypeFormerCall::CastableConcreteSubtype:
		return Verse::ETypeConstraintFlags::All;
	case ETypeFormerCall::None:
	case ETypeFormerCall::Tuple:
	case ETypeFormerCall::Subtype:
	case ETypeFormerCall::Generator:
	case ETypeFormerCall::NotHandled:
	default:
		return Verse::ETypeConstraintFlags::None;
	}
}

// As ValidateNonAttributeType of an operand of a type former (LSA:15153-15154, 15172-15173, 15219-15220, 15312-15315,
// 15384-15385, 15413-15416), a task that runs once the types exist: the operand is kept for the validation of the
// definition. A type variable is no class.
static void AddTypeOperand(const FTypeExpressionScope& Scope, const FTypeExpression& Operand, const VerseInc::CExpressionBase& Node)
{
	if (Scope.Operands == nullptr || FindUnknownBound(Scope.Function, Operand.NegativeType) != nullptr || FindUnknownBound(Scope.Function, Operand.PositiveType) != nullptr
		|| Scope.Operands->ContainsByPredicate([&Node](const FTypeOperandUse& Other) { return Other.Node == &Node; }))
	{
		return;
	}
	Scope.Operands->Add(FTypeOperandUse{Operand.NegativeType, Operand.PositiveType, &Node});
}

// As the Class case of AnalyzeIdentifier where the result is used as no type, attribute or macro (LSA:13777-13792), of an
// argument of a call that names a class: a rule of the use, made where the names are checked. False if not handled.
static bool RequireNoAttributeClassArgument(const FTypeExpressionScope& Scope, const FTypeExpression& Argument, const VerseInc::CExpressionBase& Node)
{
	if (Scope.UseChecks == nullptr || Argument.Kind != ETypeExpressionKind::IsType || Argument.Definition.IsNullOrEmpty() || Node.GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved
		|| FindUnknownBound(Scope.Function, Argument.PositiveType) != nullptr)
	{
		return true;
	}
	const FClassType* Class = Argument.PositiveType.Get()->As<FClassType>();
	if (Class == nullptr || Class->Definition.Declaration != Argument.Definition)
	{
		// A type alias, or no class
		return true;
	}
	return RequireNoAttributeClass(MakeDefinitionUse(Scope), Node, Argument.Definition);
}

bool ValidateTypeOperandUse(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeOperandUse& Operand, FGlitchList& Glitches)
{
	const int32 NumGlitches = Glitches.Glitches.Num();
	if (!ValidateNonAttributeType(Context, Project, Operand.NegativeType, *Operand.Node, Glitches))
	{
		return false;
	}
	return Glitches.Glitches.Num() != NumGlitches || ValidateNonAttributeType(Context, Project, Operand.PositiveType, *Operand.Node, Glitches);
}

static void AnalyzeArrayTypeFormer(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprArrayTypeFormer& Former, FTypeExpression& Result)
{
	FTypeExpression Element;
	AnalyzeTypeTypes(Context, Project, Scope, *Former.GetInnerTypeAst(), Element);
	if (Element.Kind != ETypeExpressionKind::IsType)
	{
		// Not handled
		return;
	}

	AddTypeOperand(Scope, Element, *Former.GetInnerTypeAst());
	Result = MakeArrayTypeFormer(Context, Element);
}

const VerseInc::CExpressionBase* GetMapKeyType(const VerseInc::CExprMapTypeFormer& Former)
{
	if (Former.KeyTypeAsts().Num() != 1)
	{
		// An error, which AnalyzeMapTypeFormer reports
		return nullptr;
	}
	return &*Former.KeyTypeAsts()[0];
}

// Whether the payload types of the unions Type is made of can be asked for where the expression of Scope is analyzed: no
// type expression they are made with is that one, or may read it (AreUnionPayloadsApart)
static bool AreUnionPayloadsKnown(IQueryContext& Context, const FTypeExpressionScope& Scope, const TQueryHandle<FType>& Type)
{
	if (FindUnknownBound(Scope.Function, Type) != nullptr)
	{
		return true;
	}

	const auto AreKnown = [&Context, &Scope](const TQueryHandle<FType>& Part) { return AreUnionPayloadsKnown(Context, Scope, Part); };
	const FType& NormalType = *GetNormalType(Type).Get();
	if (NormalType.Kind == ETypeKind::Array)
	{
		return AreKnown(NormalType.As<FArrayType>()->InnerType);
	}
	if (NormalType.Kind == ETypeKind::Map)
	{
		return AreKnown(NormalType.As<FMapType>()->KeyType) && AreKnown(NormalType.As<FMapType>()->ValueType);
	}
	if (NormalType.Kind == ETypeKind::Option)
	{
		return AreKnown(NormalType.As<FOptionType>()->ValueType);
	}
	if (NormalType.Kind == ETypeKind::Tuple)
	{
		return !NormalType.As<FTupleType>()->Elements.ContainsByPredicate([&AreKnown](const TQueryHandle<FType>& Element) { return !AreKnown(Element); });
	}
	if (NormalType.Kind != ETypeKind::Union)
	{
		return true;
	}

	// The union the expression is in, where it is in the value domain of a variant
	TQueryHandle<FScope> MemberScope = Scope.Scope;
	while (MemberScope.Get()->Kind == EScopeKind::Function)
	{
		MemberScope = MemberScope.Get()->Parent;
	}
	const TQueryHandle<FDefinition> Running = MemberScope.Get()->Kind == EScopeKind::Union ? MemberScope.Get()->Type : TQueryHandle<FDefinition>();
	return AreUnionPayloadsApart(Context, static_cast<const FDefinitionType&>(NormalType).Definition.Declaration, Running);
}

// Whether the comparability of Type reads the members of a struct, or the super types or the attributes of a class or
// interface, which the legacy compiler knows when it asks and which may name the type that is being made. Of a union it
// reads the payload types, which the caller knows can be asked for (AreUnionPayloadsKnown): Unions has those asked of.
PRAGMA_DISABLE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS
static bool ReadsOtherDefinitions(FTypeRelationContext& Relation, const TQueryHandle<FType>& Type, TArray<TQueryHandle<FDefinition>>& Unions)
{
	if (FindUnknownBound(Relation.Function, Type) != nullptr)
	{
		return false;
	}

	const FType& NormalType = *GetNormalType(Type).Get();
	switch (NormalType.Kind)
	{
	case ETypeKind::Class:
	{
		// A built-in class has no kind here, and the class of a parametric type has the attributes of its function
		const TQueryHandle<FDefinition>& Declaration = NormalType.As<FClassType>()->Definition.Declaration;
		EClassDefinitionKind ClassKind = EClassDefinitionKind::Class;
		const VerseInc::CExprMacroCall* MacroCall = Declaration.IsNullOrEmpty() || Declaration.Get()->Kind == EDeclarationKind::Function ? nullptr
			: GetClassMacroCall(Relation.Context, *Declaration.Get(), ClassKind);
		if (MacroCall == nullptr || ClassKind == EClassDefinitionKind::Struct || MacroCall->Clauses().Num() != 1)
		{
			return true;
		}

		// With no super type list and no attribute it is not comparable
		const VerseInc::CExprDefinition& DefinitionNode = static_cast<const VerseInc::CExprDefinition&>(*Declaration.Get()->Node.Get());
		return MacroCall->Name()->HasAttributes() || DefinitionNode.HasAttributes() || (DefinitionNode.Element() && DefinitionNode.Element()->HasAttributes());
	}
	case ETypeKind::Array:
		return ReadsOtherDefinitions(Relation, NormalType.As<FArrayType>()->InnerType, Unions);
	case ETypeKind::Map:
		return ReadsOtherDefinitions(Relation, NormalType.As<FMapType>()->KeyType, Unions) || ReadsOtherDefinitions(Relation, NormalType.As<FMapType>()->ValueType, Unions);
	case ETypeKind::Option:
		return ReadsOtherDefinitions(Relation, NormalType.As<FOptionType>()->ValueType, Unions);
	case ETypeKind::Tuple:
		for (const TQueryHandle<FType>& Element : NormalType.As<FTupleType>()->Elements)
		{
			if (ReadsOtherDefinitions(Relation, Element, Unions))
			{
				return true;
			}
		}
		return false;
	case ETypeKind::Union:
	{
		// A union that contains itself is asked of once
		const TQueryHandle<FDefinition>& Union = static_cast<const FDefinitionType&>(NormalType).Definition.Declaration;
		if (Unions.Contains(Union))
		{
			return false;
		}
		Unions.Add(Union);
		for (const FTypeMember& Member : Relation.Context.Execute(TypeMembersQuery, Union).Get()->Members)
		{
			// A payload that is not handled is no more to GetComparability
			const FUnionVariantType& Variant = *Relation.Context.Execute(UnionVariantTypeQuery, Relation.Project, Member.Definition).Get();
			if (Variant.Kind != EUnionVariantTypeKind::HasType || ReadsOtherDefinitions(Relation, Variant.PositivePayloadType, Unions))
			{
				return true;
			}
		}
		return false;
	}
	case ETypeKind::Variable:
		return true;
	default:
		return false;
	}
}
PRAGMA_RESTORE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS

// Whether Type is, or is made of, a type variable of Function or of one around it whose bound is not known yet: the
// variable has no content until the signature it is of is analyzed, so each part is tested before it is read
static bool HasUnknownBound(FFunctionState* Function, const TQueryHandle<FType>& Type)
{
	TQueryHandle<FType> Normal = Type;
	for (;;)
	{
		if (Normal.Identity.IsZero())
		{
			return false;
		}
		if (FindUnknownBound(Function, Normal) != nullptr)
		{
			return true;
		}
		const FAliasType* Alias = Normal.Get()->As<FAliasType>();
		if (Alias == nullptr)
		{
			break;
		}
		Normal = Alias->AliasedType;
	}

	const auto Has = [Function](const TQueryHandle<FType>& Part) { return HasUnknownBound(Function, Part); };
	const auto HaveArguments = [&Has](TConstArrayView<FTypeVariableSubstitution> Substitutions)
	{
		return Substitutions.ContainsByPredicate([&Has](const FTypeVariableSubstitution& Substitution) { return Has(Substitution.NegativeType) || Has(Substitution.PositiveType); });
	};
	const FType& NormalType = *Normal.Get();
	switch (NormalType.Kind)
	{
	case ETypeKind::Class:
		return HaveArguments(NormalType.As<FClassType>()->TypeVariableSubstitutions);
	case ETypeKind::Union:
		return HaveArguments(NormalType.As<FUnionType>()->TypeVariableSubstitutions);
	case ETypeKind::Array:
		return Has(NormalType.As<FArrayType>()->InnerType);
	case ETypeKind::Generator:
		return Has(NormalType.As<FGeneratorType>()->InnerType);
	case ETypeKind::Map:
		return Has(NormalType.As<FMapType>()->KeyType) || Has(NormalType.As<FMapType>()->ValueType);
	case ETypeKind::Option:
		return Has(NormalType.As<FOptionType>()->ValueType);
	case ETypeKind::Tuple:
		return NormalType.As<FTupleType>()->Elements.ContainsByPredicate(Has);
	case ETypeKind::Named:
		return Has(NormalType.As<FNamedType>()->ValueType);
	case ETypeKind::TypeType:
		return Has(NormalType.As<FTypeType>()->NegativeType) || Has(NormalType.As<FTypeType>()->PositiveType);
	case ETypeKind::Pointer:
		return Has(NormalType.As<FPointerType>()->NegativeValueType) || Has(NormalType.As<FPointerType>()->PositiveValueType);
	case ETypeKind::Reference:
		return Has(NormalType.As<FReferenceType>()->NegativeValueType) || Has(NormalType.As<FReferenceType>()->PositiveValueType);
	case ETypeKind::Function:
		return Has(NormalType.As<FFunctionType>()->ParamsType) || Has(NormalType.As<FFunctionType>()->ReturnType);
	case ETypeKind::Unknown:
	case ETypeKind::False:
	case ETypeKind::True:
	case ETypeKind::Void:
	case ETypeKind::Any:
	case ETypeKind::Comparable:
	case ETypeKind::Logic:
	case ETypeKind::Int:
	case ETypeKind::Rational:
	case ETypeKind::Float:
	case ETypeKind::Char8:
	case ETypeKind::Char32:
	case ETypeKind::Path:
	case ETypeKind::Range:
	case ETypeKind::Module:
	case ETypeKind::Enumeration:
	case ETypeKind::Variable:
	case ETypeKind::Persistable:
	case ETypeKind::Object:
	case ETypeKind::Alias:
	case ETypeKind::Slot:
	default:
		return false;
	}
}

// What ValidateMapKeyType of the legacy compiler reports of KeyType by. False where the check is not made;
// bOutReadsOtherDefinitions then says whether it is one to make once the types exist.
static bool GetMapKeyComparability(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const TQueryHandle<FType>& KeyType, EComparability& OutComparability,
	bool& bOutReadsOtherDefinitions)
{
	OutComparability = EComparability::ComparableAndHashable;
	bOutReadsOtherDefinitions = false;
	if (HasUnknownBound(Scope.Function, KeyType))
	{
		// A type variable whose bound is not known yet, or a type made of one: the check is made after the types exist,
		// when the bound is known
		bOutReadsOtherDefinitions = true;
		return false;
	}

	if (IsUnknownType(KeyType))
	{
		// The type of an expression that is an error: nothing is reported of it
		return true;
	}

	const TQueryHandle<FType> KeyNormalType = GetNormalType(KeyType);
	const uint32 UploadedAtFNVersion = GetUploadedAtFNVersion(*Scope.Scope.Get());
	FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
	TArray<TQueryHandle<FDefinition>> Unions;
	if (!AreUnionPayloadsKnown(Context, Scope, KeyNormalType) || ReadsOtherDefinitions(Relation, KeyNormalType, Unions))
	{
		// A key that is, or is made of, a struct, a class or interface with a super type list or an attribute, or a type
		// variable, a union with such a payload among them: the check is made after the types exist, as the
		// Deferred_ValidateAttributes task it is in the legacy compiler (ValidateMapKeyUse)
		bOutReadsOtherDefinitions = true;
		return false;
	}

	if (!GetComparability(Relation, KeyNormalType, OutComparability))
	{
		return false;
	}
	if (!VerseLegacy::VerseFN::UploadedAtFNVersion::OptionTypeDoesntIgnoreValueHashability(UploadedAtFNVersion) && KeyNormalType.Get()->Kind == ETypeKind::Option)
	{
		// TODO: before 31.00 an option was hashable where its value was comparable
		return false;
	}
	return true;
}

bool IsMapKeyTypeChecked(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const TQueryHandle<FType>& KeyType)
{
	EComparability Comparability = EComparability::Incomparable;
	bool bReadsOtherDefinitions = false;
	return GetMapKeyComparability(Context, Project, Scope, KeyType, Comparability, bReadsOtherDefinitions);
}

// As the glitch of ValidateMapKeyType (LSA:15260-15280) of a key type that is Comparability
static void ReportMapKeyComparability(IQueryContext& Context, const FTypeExpressionScope& Scope, EComparability Comparability, const TQueryHandle<FType>& KeyType, const VerseInc::CExpressionBase& ErrorNode)
{
	switch (Comparability)
	{
	case EComparability::Incomparable:
		ReportGlitch(Scope, ErrorNode, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
			uLang::CUTF8String("'%s' cannot be used as the type of map keys because it is not comparable for equality.", AsCode(Context, *KeyType.Get()).AsCString()));
		break;
	case EComparability::Comparable:
		ReportGlitch(Scope, ErrorNode, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
			uLang::CUTF8String("Use of '%s' as a map key is not yet implemented.", AsCode(Context, *KeyType.Get()).AsCString()));
		break;
	case EComparability::ComparableAndHashable:
		break;
	}
}

// Whether Type, made in the signature of Function, may be or be made of a type variable of that function or of one around
// it. False only of what is known to have none.
static bool MayHaveTypeVariable(FFunctionState* Function, const TQueryHandle<FType>& Type)
{
	bool bTypeVariables = false;
	for (const FFunctionState* State = Function; State != nullptr; State = State->Enclosing)
	{
		bTypeVariables = bTypeVariables || !State->TypeVariables.IsEmpty();
	}
	if (!bTypeVariables)
	{
		return false;
	}
	if (FindUnknownBound(Function, Type) != nullptr)
	{
		return true;
	}

	const auto MayArgumentsHave = [Function](TConstArrayView<FTypeVariableSubstitution> Substitutions)
	{
		return Substitutions.ContainsByPredicate([Function](const FTypeVariableSubstitution& Substitution)
		{
			return MayHaveTypeVariable(Function, Substitution.NegativeType) || MayHaveTypeVariable(Function, Substitution.PositiveType);
		});
	};
	const FType& NormalType = *GetNormalType(Type).Get();
	switch (NormalType.Kind)
	{
	case ETypeKind::False:
	case ETypeKind::True:
	case ETypeKind::Void:
	case ETypeKind::Any:
	case ETypeKind::Comparable:
	case ETypeKind::Logic:
	case ETypeKind::Int:
	case ETypeKind::Rational:
	case ETypeKind::Float:
	case ETypeKind::Char8:
	case ETypeKind::Char32:
	case ETypeKind::Path:
	case ETypeKind::Enumeration:
	case ETypeKind::Persistable:
		return false;
	case ETypeKind::Class:
		return MayArgumentsHave(NormalType.As<FClassType>()->TypeVariableSubstitutions);
	case ETypeKind::Union:
		return MayArgumentsHave(NormalType.As<FUnionType>()->TypeVariableSubstitutions);
	case ETypeKind::Array:
		return MayHaveTypeVariable(Function, NormalType.As<FArrayType>()->InnerType);
	case ETypeKind::Map:
		return MayHaveTypeVariable(Function, NormalType.As<FMapType>()->KeyType) || MayHaveTypeVariable(Function, NormalType.As<FMapType>()->ValueType);
	case ETypeKind::Option:
		return MayHaveTypeVariable(Function, NormalType.As<FOptionType>()->ValueType);
	case ETypeKind::Tuple:
		return NormalType.As<FTupleType>()->Elements.ContainsByPredicate([Function](const TQueryHandle<FType>& Element) { return MayHaveTypeVariable(Function, Element); });
	case ETypeKind::Unknown:
	case ETypeKind::Range:
	case ETypeKind::TypeType:
	case ETypeKind::Module:
	case ETypeKind::Generator:
	case ETypeKind::Pointer:
	case ETypeKind::Reference:
	case ETypeKind::Function:
	case ETypeKind::Variable:
	case ETypeKind::Named:
	case ETypeKind::Object:
	case ETypeKind::Alias:
	case ETypeKind::Slot:
	default:
		return true;
	}
}

bool ValidateMapKeyUse(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const FMapKeyUse& MapKey, FGlitchList& Glitches)
{
	const TQueryHandle<FType> KeyNormalType = GetNormalType(MapKey.KeyType);
	const uint32 UploadedAtFNVersion = GetUploadedAtFNVersion(*Scope.Scope.Get());
	if (!VerseLegacy::VerseFN::UploadedAtFNVersion::OptionTypeDoesntIgnoreValueHashability(UploadedAtFNVersion) && KeyNormalType.Get()->Kind == ETypeKind::Option)
	{
		// TODO: before 31.00 an option was hashable where its value was comparable
		return false;
	}

	// A type variable of a signature in the key has its bound by now
	FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, nullptr};
	EComparability Comparability = EComparability::Incomparable;
	if (!GetComparability(Relation, KeyNormalType, Comparability))
	{
		return false;
	}

	FTypeExpressionScope ReportScope = Scope;
	ReportScope.Glitches = &Glitches;
	ReportMapKeyComparability(Context, ReportScope, Comparability, MapKey.KeyType, *MapKey.Node);
	return true;
}

// As ValidateMapKeyType of the legacy compiler for the key type a map type former names
static void ValidateMapKeyType(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const TQueryHandle<FType>& KeyType, const VerseInc::CExpressionBase& ErrorNode)
{
	EComparability Comparability = EComparability::Incomparable;
	bool bReadsOtherDefinitions = false;
	if (Scope.Glitches == nullptr && Scope.MapKeys == nullptr)
	{
		// Nothing is reported here
		return;
	}
	if (!GetMapKeyComparability(Context, Project, Scope, KeyType, Comparability, bReadsOtherDefinitions))
	{
		// The check is not made here. Where it reads other definitions the validation of the definition makes it.
		if (bReadsOtherDefinitions && Scope.MapKeys != nullptr
			&& !Scope.MapKeys->ContainsByPredicate([&ErrorNode](const FMapKeyUse& MapKey) { return MapKey.Node == &ErrorNode; }))
		{
			Scope.MapKeys->Add(FMapKeyUse{KeyType, &ErrorNode});
		}
		return;
	}
	ReportMapKeyComparability(Context, Scope, Comparability, KeyType, ErrorNode);
}

static void AnalyzeMapTypeFormer(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprMapTypeFormer& Former, FTypeExpression& Result)
{
	const VerseInc::CExpressionBase* KeyType = GetMapKeyType(Former);
	if (KeyType == nullptr)
	{
		// The former is an error
		ReportGlitch(Scope, Former, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument, "Map type constructor expects exactly one key type argument");
		SetUnknownType(Context, Result);
		return;
	}

	FTypeExpression Key;
	AnalyzeTypeTypes(Context, Project, Scope, *KeyType, Key);

	FTypeExpression Value;
	AnalyzeTypeTypes(Context, Project, Scope, *Former.ValueTypeAst(), Value);

	if (Key.Kind != ETypeExpressionKind::IsType || Value.Kind != ETypeExpressionKind::IsType)
	{
		// Not handled
		return;
	}

	if (!AreUnionPayloadsKnown(Context, Scope, Key.NegativeType) && (Scope.bSuperType || Scope.bAttribute || MayHaveTypeVariable(Scope.Function, Key.NegativeType)))
	{
		// TODO: a key made of a union whose payload types may be made with this expression, as the union that is a key in
		// its own payload, or one with a payload written with a type alias, a function or data, where no validation of a
		// definition makes the check after the types exist: in a super type, in an attribute, and a key that may be made
		// of a type variable of a signature
		return;
	}

	AddTypeOperand(Scope, Key, *KeyType);
	AddTypeOperand(Scope, Value, *Former.ValueTypeAst());
	ValidateMapKeyType(Context, Project, Scope, Key.NegativeType, *KeyType);
	Result = MakeMapTypeFormer(Context, Key, Value);
}

// As GetTypeTypes of ETypeTypesTag::Function, for Function, what Node denotes: reported, and the types stay those of the
// function's parameters and of what it returns
static void TakeFunctionAsType(const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node, FTypeExpression& Function)
{
	check(Function.Kind == ETypeExpressionKind::IsFunction);
	if (Scope.Glitches != nullptr)
	{
		ReportExpectedType(*Scope.Glitches, Node, Function);
	}
	Function.Kind = ETypeExpressionKind::IsType;
	Function.Definition = TQueryHandle<FDefinition>();
	Function.Effects = FEffectSet();
	Function.ErrorDesc = uLang::CUTF8String();
}

static void AnalyzeOptionTypeFormer(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprOptionTypeFormer& Former, FTypeExpression& Result)
{
	const VerseInc::CExpressionBase& ValueNode = *Former.GetInnerTypeAst();
	FTypeExpression Value;
	AnalyzeTypeExpression(Context, Project, Scope, ValueNode, Value);
	if (Value.Kind == ETypeExpressionKind::NotType)
	{
		if (!HasVstNode(GetPlacedExpression(ValueNode)))
		{
			// TODO: an expression with no Vst node of its own
			return;
		}
		if (!Value.Definition.Identity.IsZero() && (Value.Definition.Get()->Kind == EDeclarationKind::Data || Value.Definition.Get()->Kind == EDeclarationKind::Parameter))
		{
			// As LSA:15135-15146: the data takes the former's place, and what reads it there reports that it is no type
			ReportGlitch(Scope, GetPlacedExpression(ValueNode), VerseLegacy::EDiagnostic::ErrSemantic_NamedOrOptNonType,
				uLang::CUTF8String("Either `%s` should be a type or it is mistakenly a `?named` argument without a `:= Value`. Also note that parameters variables do not need to be named with a `?` in their function body.",
					Value.Definition.Get()->Name.AsCString()));
			Result = MoveTemp(Value);
			return;
		}
		if (Scope.Glitches != nullptr)
		{
			ReportExpectedType(*Scope.Glitches, ValueNode, Value);
		}
		SetUnknownType(Context, Value);
	}
	else if (Value.Kind == ETypeExpressionKind::IsFunction)
	{
		TakeFunctionAsType(Scope, ValueNode, Value);
	}
	else if (Value.Kind == ETypeExpressionKind::NotHandled)
	{
		AnalyzeValueInTypePosition(Context, Scope, ValueNode, Value);
	}
	if (Value.Kind != ETypeExpressionKind::IsType)
	{
		// Not handled
		return;
	}

	AddTypeOperand(Scope, Value, ValueNode);
	Result = MakeOptionTypeFormer(Context, Value);
}

static void AnalyzeTupleType(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, FTypeExpression& Result)
{
	// The type is made anyway
	ReportTypeFormerBrackets(Scope, Invocation, ETypeFormerCall::Tuple);

	// Every element is analyzed, for what each reports
	bool bHandled = true;
	TArray<FTypeExpression> Elements;
	for (const VerseInc::CExpressionBase* ElementNode : GetTupleTypeElements(Invocation))
	{
		FTypeExpression& Element = Elements.AddDefaulted_GetRef();
		AnalyzeTypeTypes(Context, Project, Scope, *ElementNode, Element);
		bHandled = bHandled && Element.Kind == ETypeExpressionKind::IsType;
	}
	if (!bHandled)
	{
		return;
	}

	const TArray<const VerseInc::CExpressionBase*> ElementNodes = GetTupleTypeElements(Invocation);
	for (int32 Index = 0; Index < Elements.Num(); ++Index)
	{
		AddTypeOperand(Scope, Elements[Index], *ElementNodes[Index]);
	}
	Result = MakeTupleType(Context, Elements);
}

bool IsAttributeHack(const VerseInc::SAttribute& Attribute, const uLang::CUTF8String& ClassName)
{
	const VerseInc::CExpressionBase* Expression = Attribute._Expression.Get();
	if (Expression->GetNodeType() == VerseInc::EAstNodeType::MacroCall)
	{
		Expression = static_cast<const VerseInc::CExprMacroCall&>(*Expression).Name().Get();
	}

	return VerseInc::IsPlainIdentifier(*Expression, ClassName);
}

FEffectSet GetEffectsFromAttributes(const FScope& Scope, const VerseInc::CExpressionBase& Attributed, const FBuiltInTable& Table, const FEffectSet& DefaultEffects, FGlitchList* Glitches)
{
	// As FindAllAttributeIdentifiersHack: the first effect class each attribute is the name of
	TArray<TQueryHandle<FBuiltInDefinition>> EffectClasses;
	TArray<const VerseInc::CExpressionBase*> EffectAttributes;
	for (const VerseInc::SAttribute& Attribute : Attributed._Attributes)
	{
		for (const FEffectDescriptor& Descriptor : Table.EffectDescriptorTables.Latest)
		{
			if (IsAttributeHack(Attribute, Descriptor.Class.Get()->Name))
			{
				EffectClasses.Add(Descriptor.Class);
				EffectAttributes.Add(Attribute._Expression.Get());
				break;
			}
		}
	}

	// An effect that is there twice, for each two of them. The set is made anyway.
	if (Glitches != nullptr)
	{
		for (int32 I = 0; I < EffectClasses.Num(); ++I)
		{
			for (int32 J = I + 1; J < EffectClasses.Num(); ++J)
			{
				if (EffectClasses[I] == EffectClasses[J])
				{
					ReportGlitch(*Glitches, *EffectAttributes[I], VerseLegacy::EDiagnostic::ErrSemantic_InvalidEffectDeclaration,
						uLang::CUTF8String("Redundant effect attribute <%s>", EffectClasses[I].Get()->Name.AsCString()));
				}
			}
		}
	}

	FConvertEffectClassesError Error;
	const TOptional<FEffectSet> Effects = ConvertEffectClassesToEffectSet(Table, EffectClasses, DefaultEffects, &Error, GetUploadedAtFNVersion(Scope));
	if (!Effects.IsSet())
	{
		// Only the first two that may not be used together, and the set that is made anyway
		if (Glitches != nullptr)
		{
			ReportGlitch(*Glitches, Attributed, VerseLegacy::EDiagnostic::ErrSemantic_InvalidEffectDeclaration,
				uLang::CUTF8String("Effect attribute <%s> cannot be combined with <%s>", Error.First.Get()->Name.AsCString(), Error.Second.Get()->Name.AsCString()));
		}
		return Error.ResultSet;
	}
	return Effects.GetValue();
}

void ReportGlitch(const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node, VerseLegacy::EDiagnostic Id, uLang::CUTF8String Message)
{
	// TODO: a node with no Vst node of its own, which the legacy compiler reports on the node it is analyzing (_Context._VstNode)
	if (Scope.Glitches != nullptr && !Node.GetMappedVstNode().Member.IsNullOrEmpty())
	{
		ReportGlitch(*Scope.Glitches, Node, Id, MoveTemp(Message));
	}
}

void ReportExpectedType(FGlitchList& Glitches, const VerseInc::CExpressionBase& Node, const FTypeExpression& TypeExpression)
{
	check(TypeExpression.Kind == ETypeExpressionKind::NotType || TypeExpression.Kind == ETypeExpressionKind::IsFunction);
	const VerseInc::CExpressionBase& Placed = GetPlacedExpression(Node);
	if (!Placed.GetMappedVstNode().Member.IsNullOrEmpty())
	{
		ReportGlitch(Glitches, Placed, VerseLegacy::EDiagnostic::ErrSemantic_ExpectedType, uLang::CUTF8String("Expected a type, got %s instead.", TypeExpression.ErrorDesc.AsCString()));
	}
}

void AnalyzeTypeTypes(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node, FTypeExpression& Result)
{
	AnalyzeTypeExpression(Context, Project, Scope, Node, Result);
	if (Result.Kind == ETypeExpressionKind::NotType)
	{
		if (Scope.Glitches != nullptr)
		{
			ReportExpectedType(*Scope.Glitches, Node, Result);
		}
		SetUnknownType(Context, Result);
	}
	else if (Result.Kind == ETypeExpressionKind::IsFunction)
	{
		TakeFunctionAsType(Scope, Node, Result);
	}
	else if (Result.Kind == ETypeExpressionKind::NotHandled)
	{
		AnalyzeValueInTypePosition(Context, Scope, Node, Result);
	}
}

// As AnalyzeNumberLiteral, AnalyzeCharLiteral and AnalyzeStringLiteral of the legacy compiler, for a literal in type position
PRAGMA_DISABLE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS
static void AnalyzeTypeLiteral(const VerseInc::CExpressionBase& Node, FTypeExpression& Result)
{
	switch (Node.GetNodeType())
	{
	case VerseInc::EAstNodeType::Literal_Number:
	{
		const VerseInc::CExprNumber& Number = static_cast<const VerseInc::CExprNumber&>(Node);
		if (Number._bIsFloat ? (Number._FloatFormat != VerseInc::CExprNumber::EFloatFormat::F64 || Number._bFloatOutOfRange) : (Number._bOverflowed || Number._Magnitude > static_cast<uint64>(MAX_int64)))
		{
			// TODO: the errors of a number literal, which is then an error (AnalyzeNumberLiteral): the glitches of expressions
			return;
		}
		SetNotType(Result, Number._bIsFloat ? "float literal" : "integer literal");
		break;
	}
	case VerseInc::EAstNodeType::Literal_Char:
		SetNotType(Result, "char literal");
		break;
	case VerseInc::EAstNodeType::Literal_String:
		SetNotType(Result, "string literal");
		break;
	default:
		break;
	}
}
PRAGMA_RESTORE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS

// As AnalyzeArrow of the legacy compiler
static void AnalyzeArrow(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprArrow& Arrow, FTypeExpression& Result)
{
	FTypeExpression Domain;
	AnalyzeTypeTypes(Context, Project, Scope, *Arrow.Domain(), Domain);

	FTypeExpression Range;
	AnalyzeTypeTypes(Context, Project, Scope, *Arrow.Range(), Range);

	if (Domain.Kind != ETypeExpressionKind::IsType || Range.Kind != ETypeExpressionKind::IsType)
	{
		// Not handled
		return;
	}

	AddTypeOperand(Scope, Domain, *Arrow.Domain());
	AddTypeOperand(Scope, Range, *Arrow.Range());
	Result = MakeArrow(Context, Domain, Range);
}

void AddParamNames(const VerseInc::CExpressionBase& Param, TArray<uLang::CUTF8String>& Names)
{
	if (Param.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(Param).GetSubExprs())
		{
			AddParamNames(*SubExpr, Names);
		}
	}
	else if (Param.GetNodeType() == VerseInc::EAstNodeType::Definition)
	{
		const VerseInc::CExpressionBase* Element = static_cast<const VerseInc::CExprDefinition&>(Param).Element().Get();
		if (Element != nullptr && Element->GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation)
		{
			Element = static_cast<const VerseInc::CExprInvocation&>(*Element).GetCallee().Get();
		}
		if (Element != nullptr && Element->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
		{
			Names.Add(uLang::CUTF8String(static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Element)._Symbol.GetText()));
		}
	}
}

bool DefinesInInnerType(const VerseInc::CAstNode& Node, const uLang::CUTF8String& TypeMacro, const TArray<uLang::CUTF8String>& Names)
{
	if (Node.GetNodeType() == VerseInc::EAstNodeType::MacroCall && VerseInc::IsPlainIdentifier(*static_cast<const VerseInc::CExprMacroCall&>(Node).Name(), TypeMacro))
	{
		for (const VerseInc::CExprMacroCall::CClause& Clause : static_cast<const VerseInc::CExprMacroCall&>(Node).Clauses())
		{
			for (const uLang::TSRef<VerseInc::CExpressionBase>& Expr : Clause.Exprs())
			{
				// The definition, or the one a `where` is of
				const VerseInc::CExpressionBase* Definition = Expr.Get();
				if (Definition->GetNodeType() == VerseInc::EAstNodeType::Definition_Where)
				{
					Definition = static_cast<const VerseInc::CExprWhere&>(*Definition).Lhs().Get();
				}

				TArray<uLang::CUTF8String> DefinedNames;
				if (Definition != nullptr)
				{
					AddParamNames(*Definition, DefinedNames);
				}
				for (const uLang::CUTF8String& DefinedName : DefinedNames)
				{
					if (Names.Contains(DefinedName))
					{
						return true;
					}
				}
			}
		}
	}

	bool bDefines = false;
	Node.VisitChildrenLambda([&bDefines, &TypeMacro, &Names](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		bDefines = bDefines || DefinesInInnerType(Child, TypeMacro, Names);
	});

	return bDefines;
}

// Whether Word is under Node as an identifier
static bool NamesWord(const VerseInc::CAstNode& Node, const uLang::CUTF8String& Word)
{
	if (Node.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved && static_cast<const VerseInc::CExprIdentifierUnresolved&>(Node)._Symbol.GetText() == Word.ToStringView())
	{
		return true;
	}
	bool bNames = false;
	Node.VisitChildrenLambda([&Word, &bNames](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		bNames = bNames || NamesWord(Child, Word);
	});
	return bNames;
}

// Whether the function of a `type{..}` written in Scope may have the name Callee with nothing reported of it: the function
// is a definition of the scope of the `type` (AnalyzeFunctionDefinition), whose name is no reserved one (LSA:9802-9805) and
// is ambiguous with any other definition of the name that the scope sees
static bool IsFreeFunctionTypeName(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, const VerseInc::CExprIdentifierUnresolved& Callee)
{
	const uLang::CUTF8String Name(Callee._Symbol.GetText());
	const FScope& ScopeData = *Scope.Scope.Get();
	if (Callee.Context() || Callee.Qualifier() || !IsNonReservedSymbol(Context, Name.ToStringView(), ScopeData.Package.Get()->EffectiveVerseVersion, GetUploadedAtFNVersion(ScopeData)))
	{
		return false;
	}
	if (GetOverriddenMembers(Context, Scope.Scope, Name).Kind != EOverriddenMembers::None)
	{
		return false;
	}
	const FIdentifierLookup Lookup = LookupName(Context, Scope.Scope, Name);
	if (Lookup.Kind != EIdentifierLookupKind::Scope || !FoundNothing(Lookup))
	{
		return false;
	}

	// A parameter of the function itself is such a definition too
	return !Invocation.GetArgument() || !NamesWord(*Invocation.GetArgument(), Name);
}

bool IsFunctionTypeDefinition(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprDefinition& Definition)
{
	const VerseInc::CExpressionBase* Element = Definition.Element().Get();
	if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
	{
		// TODO: a definition that is no function is ErrSemantic_Unsupported, "type does not yet support subexpressions other than
		// function declarations and 'where' clauses." (AnalyzeMacroCall_Type), unless what AnalyzeDefinition makes of it is an
		// error; `var F()` is ErrSemantic_Unimplemented
		return false;
	}

	const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Element);
	const VerseInc::CExpressionBase* Callee = Invocation.GetCallee().Get();
	const FTypeFormerWords* Words = Context.GetQueryData<FTypeFormerWords>();
	if (Callee == nullptr || Callee->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved || Callee->HasAttributes() || Definition.HasAttributes()
		|| Invocation._CallsiteBracketStyle == VerseInc::CExprInvocation::EBracketingStyle::SquareBrackets)
	{
		// TODO: an extension method, attributes on the name or the definition, and ErrSemantic_SquareBracketFuncDefsDisallowed
		return false;
	}
	if (!VerseInc::IsPlainIdentifier(*Callee, Words->Underscore) && !IsFreeFunctionTypeName(Context, Scope, Invocation, static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Callee)))
	{
		// TODO: a function with a reserved name (ErrSemantic_RedefinitionOfReservedIdentifier) or with a name the scope sees
		// another definition of, which the two are ambiguous by (RequireUnambiguousDefinition)
		return false;
	}
	if (!Definition.ValueDomain() || Definition.Value())
	{
		// A body is an error, which AnalyzeFunctionType reports.
		// TODO: with no return type it is a parametric type, which returns a flow type.
		return false;
	}
	return true;
}

// The function with no body of `type{_(:int)<transacts>:int}`
static void AnalyzeFunctionType(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprDefinition& Definition, FTypeExpression& Result)
{
	if (!IsFunctionTypeDefinition(Context, Scope, Definition))
	{
		const VerseInc::CExpressionBase* Element = Definition.Element().Get();
		if (Element != nullptr && Element->GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation && Definition.ValueDomain() && Definition.Value() && !Definition.HasAttributes())
		{
			const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Element);
			const VerseInc::CExpressionBase* Callee = Invocation.GetCallee().Get();
			if (Callee != nullptr && Callee->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved && !Callee->HasAttributes()
				&& !static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Callee).Context() && !static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Callee).Qualifier()
				&& Invocation._CallsiteBracketStyle != VerseInc::CExprInvocation::EBracketingStyle::SquareBrackets)
			{
				// As AnalyzeMacroCall_Type: a function with a body
				// TODO: the type, which is the function's all the same, and what the analysis of its signature and body reports
				ReportGlitch(Scope, Definition, VerseLegacy::EDiagnostic::ErrSemantic_Unsupported, "`type` does not yet support function definitions with a body");
			}
		}
		return;
	}

	FFunctionSignature Signature;
	AnalyzeFunctionSignature(Context, Project, Scope, Definition, TQueryHandle<FDefinition>(), Signature);
	if (Signature.Kind != EFunctionSignatureKind::HasSignature)
	{
		// Not handled: the TODOs are in AnalyzeFunctionSignature
		return;
	}

	// The function's _NegativeType and the type of its signature
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Signature.NegativeType;
	Result.PositiveType = Signature.PositiveType;
}

// What the analysis of the right side of a `where` comes to
enum class EWhereRange : uint8
{
	NotHandled,

	// Reported: the `where` is an error (ReplaceWhereWithError)
	Error,

	Range,
};

// As NotRange of AnalyzeWhere and of what it calls (LSA:12198-12202): the glitch of a `where` that is no range of numbers
static EWhereRange ReportNotRange(const FTypeExpressionScope& Scope, const VerseInc::CExprWhere& Where, const char* WhereContext)
{
	ReportGlitch(Scope, Where, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, MakeNotRangeMessage(WhereContext));
	return EWhereRange::Error;
}

// Whether Operand, an operand of a `where`, is an expression whose analysis makes no data and no number literal whatever
// it finds: a call, arithmetic of two operands
static bool IsWhereExpression(const VerseInc::CExpressionBase& Operand)
{
	const VerseInc::EAstNodeType NodeType = Operand.GetNodeType();
	return !Operand.HasAttributes() && (NodeType == VerseInc::EAstNodeType::Invoke_Invocation || NodeType == VerseInc::EAstNodeType::Invoke_BinaryArithmetic);
}

// Of an operand of a comparison of a `where`: the number literal it is, with each `-` on it, null if it is none
static const VerseInc::CExprNumber* GetWhereNumber(const VerseInc::CExpressionBase& Operand, bool& bOutNegative)
{
	// A `-` on a number literal folds into it (AnalyzeUnaryArithmetic)
	const VerseInc::CExpressionBase* Immediate = &Operand;
	bOutNegative = false;
	while (Immediate->GetNodeType() == VerseInc::EAstNodeType::Invoke_UnaryArithmetic)
	{
		bOutNegative = !bOutNegative;
		Immediate = static_cast<const VerseInc::CExprUnaryArithmetic&>(*Immediate).Operand().Get();
	}
	return Immediate->GetNodeType() == VerseInc::EAstNodeType::Literal_Number ? static_cast<const VerseInc::CExprNumber*>(Immediate) : nullptr;
}

// Whether the analysis of Number, a number literal with or without a `-` on it, reports nothing
static bool IsValidWhereNumber(const VerseInc::CExprNumber& Number, bool bNegative)
{
	// TODO: the errors of a number literal (AnalyzeNumberLiteral), WarnSemantic_DeprecatedOctalLiteral among them
	return Number._bIsFloat ? (Number._FloatFormat == VerseInc::CExprNumber::EFloatFormat::F64 && !Number._bFloatOutOfRange)
		: (!Number._bOverflowed && Number._Magnitude <= static_cast<uint64>(MAX_int64) + (bNegative ? 1 : 0));
}

// What an operand of a comparison of a `where` is once the legacy compiler has analyzed it as an expression
enum class EWhereOperand : uint8
{
	NotHandled,

	// The definition on the left of the `where`
	Definition,

	// A number literal, with each `-` on it
	Number,

	// `Inf`, with or without a `-`
	Inf,

	// Data that is neither, with nothing reported of it
	OtherData,

	// An expression that is no data and no number (IsWhereExpression)
	Expression,
};

// Operand as AnalyzeAndExtractWhereBound reads it after its analysis (LSA:12243-12253): the literal of a number, whether an
// `Inf` or a number is negated
static EWhereOperand GetWhereOperand(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Operand, const uLang::CUTF8String& Name,
	const VerseInc::CExprNumber*& OutNumber, bool& bOutNegative)
{
	OutNumber = GetWhereNumber(Operand, bOutNegative);
	if (OutNumber != nullptr)
	{
		return IsValidWhereNumber(*OutNumber, bOutNegative) ? EWhereOperand::Number : EWhereOperand::NotHandled;
	}

	if (IsWhereExpression(Operand))
	{
		// What its analysis reports is of the values of the type
		if (Scope.Values != nullptr)
		{
			Scope.Values->Add(FTypePositionValue{&Operand, Scope.Scope});
		}
		return EWhereOperand::Expression;
	}

	// One `-` on a name (IsInf, LSA:12213-12217)
	const VerseInc::CExpressionBase* Named = &Operand;
	bOutNegative = Named->GetNodeType() == VerseInc::EAstNodeType::Invoke_UnaryArithmetic;
	if (bOutNegative)
	{
		Named = static_cast<const VerseInc::CExprUnaryArithmetic&>(*Named).Operand().Get();
	}
	if (Named->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved || Named->HasAttributes())
	{
		// TODO: any other expression, which is ErrSemantic_Unimplemented after what its own analysis reports
		return EWhereOperand::NotHandled;
	}
	const VerseInc::CExprIdentifierUnresolved& Identifier = static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Named);
	if (Identifier.Context())
	{
		// TODO: a name with a context
		return EWhereOperand::NotHandled;
	}
	if (VerseInc::IsPlainIdentifier(Identifier, Name))
	{
		return bOutNegative ? EWhereOperand::NotHandled : EWhereOperand::Definition;
	}

	if (GetOverriddenMembers(Context, Scope.Scope, Identifier) != EOverriddenMembers::None)
	{
		// TODO: a member of a class as a bound, which is no number (AnalyzeOverriddenMemberIdentifier)
		return EWhereOperand::NotHandled;
	}
	const FIdentifierLookup Lookup = LookupIdentifier(Context, Scope.Scope, Identifier);
	if (Lookup.Kind != EIdentifierLookupKind::Scope || Lookup.Resolved.Kind != EResolvedKind::Definition)
	{
		return EWhereOperand::NotHandled;
	}
	const FDefinition& Found = *Lookup.Resolved.Definition.Get();
	if (IsBuiltIn(Found))
	{
		// `Inf` and `NaN`, floats
		const FBuiltInDefinition& BuiltIn = *Found.BuiltIn.Get();
		if (BuiltIn.Kind != EDefinitionKind::Data)
		{
			return EWhereOperand::NotHandled;
		}
		if (BuiltIn.Name == Context.GetQueryData<FTypeExpressionWords>()->InfName)
		{
			return EWhereOperand::Inf;
		}
		return bOutNegative ? EWhereOperand::NotHandled : EWhereOperand::OtherData;
	}
	if (bOutNegative || !IsSourceMember(Found) || Found.Kind != EDeclarationKind::Data || GetDataUse(Context, Project, Scope, Lookup.Resolved.Definition) != EDataUse::HasType)
	{
		// TODO: what the analysis of the name reports: the call of the operator of a negated name, the glitches of the Data
		// case of a member of a class, a `var`, a parameter and data that is initialized later or has no type yet, and of
		// any other definition its own. Waits for expressions in a type position.
		return EWhereOperand::NotHandled;
	}
	return EWhereOperand::OtherData;
}

// One comparison of a `where` as `Name <op> <bound>`, as AnalyzeWhereRhsExpressions and AnalyzeAndExtractWhereBound of the
// legacy compiler. The bound is the literal and whether it is negated, or of a float with no literal an infinity.
static EWhereRange GetWhereBound(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprWhere& Where, const VerseInc::CExpressionBase& Clause, const uLang::CUTF8String& Name,
	bool bFloat, VerseInc::CExprComparison::EOp& OutComparator, const VerseInc::CExprNumber*& OutNumber, bool& bOutNegative)
{
	if (Clause.GetNodeType() != VerseInc::EAstNodeType::Invoke_Comparison)
	{
		return ReportNotRange(Scope, Where, "A clause in the right hand side of the `where` is not a comparison");
	}

	const VerseInc::CExprComparison& Comparison = static_cast<const VerseInc::CExprComparison&>(Clause);
	check(Comparison.GetArgument()->GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple);
	const uLang::TArray<uLang::TSRef<VerseInc::CExpressionBase>>& Operands = static_cast<const VerseInc::CExprMakeTuple&>(*Comparison.GetArgument()).GetSubExprs();
	check(Operands.Num() == 2);

	// With the name on the left
	const VerseInc::CExpressionBase* Identifier = Operands[0].Get();
	const VerseInc::CExpressionBase* Immediate = Operands[1].Get();
	OutComparator = Comparison.Op();
	if (Identifier->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved)
	{
		OutComparator = VerseLegacy::Verse::Vst::BinaryCompareOpFlip(OutComparator);
		Swap(Identifier, Immediate);
	}

	// Both operands are analyzed as expressions before either is looked at (LSA:12243-12253)
	const VerseInc::CExprNumber* IdentifierNumber = nullptr;
	bool bIdentifierNegative = false;
	const EWhereOperand IdentifierKind = GetWhereOperand(Context, Project, Scope, *Identifier, Name, IdentifierNumber, bIdentifierNegative);
	const EWhereOperand ImmediateKind = GetWhereOperand(Context, Project, Scope, *Immediate, Name, OutNumber, bOutNegative);
	if (IdentifierKind == EWhereOperand::NotHandled || ImmediateKind == EWhereOperand::NotHandled)
	{
		return EWhereRange::NotHandled;
	}

	// IsInf holds of the bound of a float alone
	if (bFloat && IdentifierKind == EWhereOperand::Inf)
	{
		if (ImmediateKind != EWhereOperand::Definition)
		{
			return ReportNotRange(Scope, Where, "Right hand side of 'where' refers to a definition that is not the one on the left side.");
		}
		OutComparator = VerseLegacy::Verse::Vst::BinaryCompareOpFlip(OutComparator);
		OutNumber = nullptr;
		bOutNegative = bIdentifierNegative;
		return EWhereRange::Range;
	}
	if (IdentifierKind != EWhereOperand::Definition)
	{
		return ReportNotRange(Scope, Where, "Right hand side of 'where' refers to a definition that is not the one on the left side.");
	}
	if (ImmediateKind == EWhereOperand::Number || (bFloat && ImmediateKind == EWhereOperand::Inf))
	{
		return EWhereRange::Range;
	}
	return ReportNotRange(Scope, Where, "Clause had non-literal, non-`Inf` number as part of a sub-expression");
}

PRAGMA_DISABLE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS
// The range of ints the comparisons of a `where` leave, as the int case of AnalyzeWhere of the legacy compiler
static EWhereRange AnalyzeIntRange(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprWhere& Where, const uLang::CUTF8String& Name, TQueryHandle<FType>& OutType)
{
	using EComparator = VerseInc::CExprComparison::EOp;

	FIntBound Min;
	FIntBound Max;
	for (const uLang::TSPtr<VerseInc::CExpressionBase>& Clause : Where.Rhs())
	{
		EComparator Comparator;
		const VerseInc::CExprNumber* Number = nullptr;
		bool bNegative = false;
		const EWhereRange Bounded = GetWhereBound(Context, Project, Scope, Where, *Clause, Name, false, Comparator, Number, bNegative);
		if (Bounded != EWhereRange::Range)
		{
			return Bounded;
		}
		if (Number->_bIsFloat)
		{
			return ReportNotRange(Scope, Where, "Right side of 'where' is comparing an int to a floating point literal");
		}

		int64 Bound = static_cast<int64>(bNegative ? ~Number->_Magnitude + 1 : Number->_Magnitude);
		switch (Comparator)
		{
		case EComparator::lt:
			if (Bound == MIN_int64)
			{
				ReportGlitch(Scope, Where, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
					"ints are currently only 64-bit so it's not possible for an int to be strictly less than the minimum int64");
				return EWhereRange::Error;
			}
			--Bound;
			[[fallthrough]];
		case EComparator::lteq:
			if (!Max.bFinite || Bound < Max.Value)
			{
				Max = FIntBound{true, Bound};
			}
			break;
		case EComparator::gt:
			if (Bound == MAX_int64)
			{
				ReportGlitch(Scope, Where, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
					"ints are currently only 64-bit so it's not possible for an int to be strictly greater than the maximum int64");
				return EWhereRange::Error;
			}
			++Bound;
			[[fallthrough]];
		case EComparator::gteq:
			if (!Min.bFinite || Bound > Min.Value)
			{
				Min = FIntBound{true, Bound};
			}
			break;
		default:
			return ReportNotRange(Scope, Where, "A comparison in the rhs is not one of <, <=, >, >=.");
		}
	}

	OutType = Context.Execute(IntTypeQuery, Min, Max);
	return EWhereRange::Range;
}

// As AnalyzeIntRange, for the float case
static EWhereRange AnalyzeFloatRange(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprWhere& Where, const uLang::CUTF8String& Name, TQueryHandle<FType>& OutType)
{
	using EComparator = VerseInc::CExprComparison::EOp;

	double Min = -std::numeric_limits<double>::infinity();
	double Max = std::numeric_limits<double>::infinity();
	for (const uLang::TSPtr<VerseInc::CExpressionBase>& Clause : Where.Rhs())
	{
		EComparator Comparator;
		const VerseInc::CExprNumber* Number = nullptr;
		bool bNegative = false;
		const EWhereRange Bounded = GetWhereBound(Context, Project, Scope, Where, *Clause, Name, true, Comparator, Number, bNegative);
		if (Bounded != EWhereRange::Range)
		{
			return Bounded;
		}
		if (Number != nullptr && !Number->_bIsFloat)
		{
			return ReportNotRange(Scope, Where, "Right side of 'where' is comparing an float to an integer literal");
		}

		// A bound with no literal is `Inf`. The bounds are inclusive: next to an infinity is the greatest float, and the
		// zero is the one away from the side the bound moves to, as zeros are not told apart.
		const double Infinity = std::numeric_limits<double>::infinity();
		double Bound = Number == nullptr ? Infinity : Number->_FloatValue;
		Bound = bNegative ? -Bound : Bound;
		switch (Comparator)
		{
		case EComparator::lt:
			if (Bound == -Infinity)
			{
				// TODO: ErrSemantic_Unimplemented, "It's not possible for a float to be strictly less than negative infinity".
				// The legacy compiler replaces the `where` alone and leaves its definition with no Ast node and the
				// identifiers of its value domain unresolved (LSA:12468-12472). What the queries make of that node is open.
				return EWhereRange::NotHandled;
			}
			Bound = Bound == Infinity ? std::numeric_limits<double>::max() : std::nexttoward(Bound != 0.0 ? Bound : -0.0, -Infinity);
			[[fallthrough]];
		case EComparator::lteq:
			Max = Max <= Bound ? Max : Bound;
			break;
		case EComparator::gt:
			if (Bound == Infinity)
			{
				// TODO: ErrSemantic_Unimplemented, "It's not possible for a float to be strictly greater than infinity", as above
				// (LSA:12491-12495)
				return EWhereRange::NotHandled;
			}
			Bound = Bound == -Infinity ? -std::numeric_limits<double>::max() : std::nexttoward(Bound != 0.0 ? Bound : 0.0, Infinity);
			[[fallthrough]];
		case EComparator::gteq:
			Min = Min >= Bound ? Min : Bound;
			break;
		default:
			return ReportNotRange(Scope, Where, "A comparison in the rhs is not one of <, <=, >, >=.");
		}
	}

	OutType = Context.Execute(FloatTypeQuery, GetFloatTypeBound(Min), GetFloatTypeBound(Max));
	return EWhereRange::Range;
}

PRAGMA_RESTORE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS

const VerseInc::CExprDefinition* GetWhereDefinition(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprWhere& Where)
{
	const VerseInc::CExpressionBase* Lhs = Where.Lhs().Get();
	if (Lhs == nullptr || Lhs->GetNodeType() != VerseInc::EAstNodeType::Definition)
	{
		// What is no definition: AnalyzeWhere
		return nullptr;
	}

	const VerseInc::CExprDefinition& Definition = static_cast<const VerseInc::CExprDefinition&>(*Lhs);
	const VerseInc::CExpressionBase* Element = Definition.Element().Get();
	if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved || Element->HasAttributes()
		|| Definition.HasAttributes() || !Definition.ValueDomain() || Definition.Value())
	{
		// TODO: a definition that is not `Name:t`: what AnalyzeDefinition makes of it, a data definition of the scope of the `type`, or the error above
		return nullptr;
	}

	const VerseInc::CExprIdentifierUnresolved& Identifier = static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Element);
	if (Identifier.Context() || Identifier.Qualifier())
	{
		// TODO: a qualified name (AnalyzeDefinitionQualifier) and an extension field
		return nullptr;
	}

	const uLang::CUTF8String Name(Identifier._Symbol.GetText());
	if (GetOverriddenMembers(Context, Scope.Scope, Name).Kind != EOverriddenMembers::None || !FoundNothing(LookupName(Context, Scope.Scope, Name)))
	{
		// TODO: the name is of another definition too: what RequireUnambiguousDefinition reports, and which one a comparison means
		return nullptr;
	}

	TArray<uLang::CUTF8String> DefinedNames;
	DefinedNames.Add(Name);
	if (DefinesInInnerType(*Definition.ValueDomain(), Context.GetQueryData<FTypeFormerWords>()->TypeMacro, DefinedNames))
	{
		// TODO: a `type{..}` in the value domain that defines the name too (RequireUnambiguousDefinition)
		return nullptr;
	}
	return &Definition;
}

// Whether Definition, the left side of a `where`, is a function with no parameters, no specifiers and no body, of a name no
// scope has, whose return type is a type nothing is reported of: the legacy compiler makes a function of it, and reports
// nothing of the function
static bool IsWhereFunction(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprDefinition& Definition)
{
	const VerseInc::CExpressionBase* Element = Definition.Element().Get();
	if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation || Element->HasAttributes()
		|| Definition.HasAttributes() || !Definition.ValueDomain() || Definition.Value() || Scope.bAttribute || Scope.bSuperType)
	{
		return false;
	}

	const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Element);
	const VerseInc::CExpressionBase* Callee = Invocation.GetCallee().Get();
	const VerseInc::CExpressionBase* Argument = Invocation.GetArgument().Get();
	if (Callee == nullptr || Callee->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved || Callee->HasAttributes()
		|| Invocation._CallsiteBracketStyle == VerseInc::CExprInvocation::EBracketingStyle::SquareBrackets
		|| Argument == nullptr || Argument->GetNodeType() != VerseInc::EAstNodeType::Invoke_MakeTuple || !static_cast<const VerseInc::CExprMakeTuple&>(*Argument).IsEmpty()
		|| Argument->HasAttributes())
	{
		// TODO: a function with parameters or with specifiers: the analysis of its signature
		return false;
	}

	const VerseInc::CExprIdentifierUnresolved& Identifier = static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Callee);
	const uLang::CUTF8String Name(Identifier._Symbol.GetText());
	if (Identifier.Context() || Identifier.Qualifier()
		|| GetOverriddenMembers(Context, Scope.Scope, Name).Kind != EOverriddenMembers::None || !FoundNothing(LookupName(Context, Scope.Scope, Name)))
	{
		// TODO: an extension method, a qualified name, and a name of another definition too (ErrSemantic_AmbiguousDefinition)
		return false;
	}

	// With no parameter the return type means in the function what it means around it
	FGlitchList Glitches;
	FTypeExpressionScope ReturnScope = Scope;
	ReturnScope.Glitches = &Glitches;
	ReturnScope.Values = nullptr;
	FTypeExpression ReturnType;
	AnalyzeTypeTypes(Context, Project, ReturnScope, *Definition.ValueDomain(), ReturnType);

	// TODO: a return type that is reported: its glitches say the function it is in
	return ReturnType.Kind == ETypeExpressionKind::IsType && !IsUnknownType(ReturnType.PositiveType) && Glitches.Glitches.IsEmpty();
}

// As AnalyzeWhere of the legacy compiler, for the range of `type{X:int where 0 <= X, X < 256}`
static void AnalyzeWhere(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprWhere& Where, FTypeExpression& Result)
{
	if (Where.GetMappedVstNode().Member.IsNullOrEmpty())
	{
		// TODO: a `where` with no Vst node of its own, which an error is reported on
		return;
	}

	// The left hand side is analyzed as an expression, which makes a data definition of a definition alone (LSA:12380-12389):
	// the comparisons are not analyzed. What that analysis reports of what is no number literal is of the values of the type.
	const VerseInc::CExpressionBase* Lhs = Where.Lhs().Get();
	if (Lhs != nullptr && Lhs->GetNodeType() != VerseInc::EAstNodeType::Definition)
	{
		bool bNegative = false;
		const VerseInc::CExprNumber* Number = GetWhereNumber(*Lhs, bNegative);
		if (Scope.Values != nullptr && (Number == nullptr || !IsValidWhereNumber(*Number, bNegative)))
		{
			Scope.Values->Add(FTypePositionValue{Lhs, Scope.Scope});
		}
		ReportNotRange(Scope, Where, "The left hand side of the `where` should be a data definition");
		SetUnknownType(Context, Result);
		return;
	}

	if (Lhs != nullptr && IsWhereFunction(Context, Project, Scope, static_cast<const VerseInc::CExprDefinition&>(*Lhs)))
	{
		// A function is no data definition (LSA:12386-12389): the comparisons are not analyzed
		ReportNotRange(Scope, Where, "The left hand side of the `where` should be a data definition");
		SetUnknownType(Context, Result);
		return;
	}

	const VerseInc::CExprDefinition* DefinitionOrNull = GetWhereDefinition(Context, Project, Scope, Where);
	if (DefinitionOrNull == nullptr)
	{
		return;
	}
	const VerseInc::CExprDefinition& Definition = *DefinitionOrNull;
	const uLang::CUTF8String Name(static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Definition.Element())._Symbol.GetText());

	// As GetFunctionTypes in the type of the definition (LSA:21789): what is no type is reported, and is the unknown type
	FTypeExpression ValueDomain;
	AnalyzeTypeTypes(Context, Project, Scope, *Definition.ValueDomain(), ValueDomain);
	if (ValueDomain.Kind != ETypeExpressionKind::IsType)
	{
		// Not handled
		return;
	}

	// The bounds start from no bound, not from those of the definition's type
	const ETypeKind LhsKind = FindUnknownBound(Scope.Function, ValueDomain.PositiveType) != nullptr ? ETypeKind::Variable : GetNormalType(ValueDomain.PositiveType).Get()->Kind;
	TQueryHandle<FType> Type;
	if (LhsKind != ETypeKind::Int && LhsKind != ETypeKind::Float)
	{
		// The `where` is an error (ReplaceWhereWithError)
		ReportGlitch(Scope, Where, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
			"The 'where' operator is only supported in function parameter definitions, or as a range-like condition on numerics");
		SetUnknownType(Context, Result);
		return;
	}
	const EWhereRange Range = LhsKind == ETypeKind::Int ? AnalyzeIntRange(Context, Project, Scope, Where, Name, Type) : AnalyzeFloatRange(Context, Project, Scope, Where, Name, Type);
	if (Range != EWhereRange::Range)
	{
		if (Range == EWhereRange::Error)
		{
			SetUnknownType(Context, Result);
		}
		return;
	}

	// One type for both (AnalyzeMacroCall_Type)
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = Type;
	Result.PositiveType = Type;
}

bool IsTypeMacroCall(IQueryContext& Context, const VerseInc::CExprMacroCall& MacroCall)
{
	return VerseInc::IsPlainIdentifier(*MacroCall.Name(), Context.GetQueryData<FTypeFormerWords>()->TypeMacro);
}

const VerseInc::CExpressionBase* GetTypeMacroValue(IQueryContext& Context, const VerseInc::CExprMacroCall& MacroCall)
{
	if (!IsTypeMacroCall(Context, MacroCall) || MacroCall.Name()->HasAttributes())
	{
		// TODO: a macro whose name is a type, `c{..}`, and every other macro (AnalyzeMacroCall).
		// Attributes on `type` are an error (MaybeAppendAttributesNotAllowedError): of the value of a type alias
		// DefinitionAttributeGlitchesQuery reports them.
		return nullptr;
	}

	if (!VerseInc::ValidateMacroForm(MacroCall, VerseInc::ESimpleMacroForm::m1))
	{
		return nullptr;
	}
	const VerseInc::CExprMacroCall::CClause& Clause = MacroCall.Clauses()[0];
	if (Clause.Exprs().Num() != 1)
	{
		// An error, which AnalyzeTypeMacro reports
		return nullptr;
	}
	return Clause.Exprs()[0].Get();
}

// As AnalyzeMacroCall_Class, AnalyzeMacroCall_Enum, AnalyzeMacroCall_Union and AnalyzeMacroCall_Module of the legacy compiler,
// of Macro where a type is written: it is not the value of a definition
static void AnalyzeDefinitionMacro(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprMacroCall& MacroCall, EDefinitionMacro Macro, FTypeExpression& Result)
{
	const bool bClass = Macro == EDefinitionMacro::Class || Macro == EDefinitionMacro::Struct || Macro == EDefinitionMacro::Interface;
	if (Macro == EDefinitionMacro::Module && MacroCall.Name()->HasAttributes())
	{
		// TODO: ErrSemantic_AttributeNotAllowed of an attribute on the name of `module` (LSA:20458)
		return;
	}
	if (ReportMacroFormInTypePosition(Scope, MacroCall, bClass ? VerseInc::ESimpleMacroForm::m1m2 : VerseInc::ESimpleMacroForm::m1))
	{
		SetUnknownType(Context, Result);
		return;
	}

	// Require that the MacroCall occurs directly as the Value subexpression of a Definition node: the macro call is an error
	ReportGlitch(Scope, MacroCall, VerseLegacy::EDiagnostic::ErrSemantic_NominalTypeInAnonymousContext);
	SetUnknownType(Context, Result);
}

// As AnalyzeMacroCall_Type of the legacy compiler: `type{..}`
PRAGMA_DISABLE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS
static void AnalyzeTypeMacro(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprMacroCall& MacroCall, FTypeExpression& Result)
{
	const EDefinitionMacro DefinitionMacro = GetDefinitionMacro(Context, MacroCall);
	if (DefinitionMacro != EDefinitionMacro::None)
	{
		AnalyzeDefinitionMacro(Context, Scope, MacroCall, DefinitionMacro, Result);
		return;
	}

	// `block{..}` in a signature
	AnalyzeBlockInTypePosition(Context, Project, Scope, MacroCall, Result);
	if (Result.Kind != ETypeExpressionKind::NotHandled)
	{
		return;
	}

	// A macro whose name is the definition of data
	AnalyzeDefinitionMacroNameInTypePosition(Context, Project, Scope, MacroCall, Result);
	if (Result.Kind != ETypeExpressionKind::NotHandled)
	{
		return;
	}

	const VerseInc::CExpressionBase* AbstractValueOrNull = GetTypeMacroValue(Context, MacroCall);
	if (AbstractValueOrNull == nullptr)
	{
		if (VerseInc::IsPlainIdentifier(*MacroCall.Name(), Context.GetQueryData<FTypeFormerWords>()->TypeMacro) && !MacroCall.Name()->HasAttributes())
		{
			// The macro call is an error
			if (!ReportMacroFormInTypePosition(Scope, MacroCall, VerseInc::ESimpleMacroForm::m1))
			{
				ReportGlitch(Scope, MacroCall, VerseLegacy::EDiagnostic::ErrSemantic_MalformedMacro, "`type` clause must contain a single expression.");
			}
			SetUnknownType(Context, Result);
		}
		return;
	}

	const VerseInc::CExpressionBase& AbstractValue = *AbstractValueOrNull;
	switch (AbstractValue.GetNodeType())
	{
	case VerseInc::EAstNodeType::Definition:
		AnalyzeFunctionType(Context, Project, Scope, static_cast<const VerseInc::CExprDefinition&>(AbstractValue), Result);
		if (Result.Kind == ETypeExpressionKind::NotHandled)
		{
			AnalyzeDataInTypeMacro(Context, Scope, static_cast<const VerseInc::CExprDefinition&>(AbstractValue), Result);
		}
		if (Result.Kind == ETypeExpressionKind::NotHandled)
		{
			AnalyzeLhsNotDefineableInTypeMacro(Context, Scope, static_cast<const VerseInc::CExprDefinition&>(AbstractValue), Result);
		}
		break;
	case VerseInc::EAstNodeType::Definition_Where:
		AnalyzeWhere(Context, Project, Scope, static_cast<const VerseInc::CExprWhere&>(AbstractValue), Result);
		break;
	case VerseInc::EAstNodeType::Identifier_Unresolved:
	case VerseInc::EAstNodeType::Literal_Number:
	case VerseInc::EAstNodeType::Literal_Char:
	case VerseInc::EAstNodeType::Literal_String:
	{
		// A value that is no error, a type too, is reported, and the macro call is an error.
		// The legacy compiler analyzes it as a value in a scope of the `type`: of a literal and of a name that is no parameter or
		// type variable that is the same.
		if (AbstractValue.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
		{
			// No member of a class is one of a function (GetOverriddenMembers)
			const VerseInc::CExprIdentifierUnresolved& ValueIdentifier = static_cast<const VerseInc::CExprIdentifierUnresolved&>(AbstractValue);
			const EOverriddenMembers Overridden = GetOverriddenMembers(Context, Scope.Scope, ValueIdentifier);
			const FIdentifierLookup Lookup = Overridden == EOverriddenMembers::None ? LookupIdentifier(Context, Scope.Scope, ValueIdentifier) : FIdentifierLookup();
			const FDefinition* Named = Lookup.Kind == EIdentifierLookupKind::Scope && Lookup.Resolved.Kind == EResolvedKind::Definition ? Lookup.Resolved.Definition.Get() : nullptr;
			if (Named != nullptr && IsFunctionMember(*Named))
			{
				// TODO: a parameter or type variable of the function, which as a value is not constrained to `type` (MaybeFunctionTypes)
				break;
			}
			if (Overridden != EOverriddenMembers::None)
			{
				// TODO: members of a class of which one may override another: the legacy compiler, which has no override link
				// here, reports each and that the name is ambiguous
				break;
			}
			if (Named != nullptr && IsSourceMember(*Named) && Named->Scope.Get()->Kind == EScopeKind::Class && (Named->Kind == EDeclarationKind::Data || Named->Kind == EDeclarationKind::Function))
			{
				// Data or a method of a class: what is reported of one named in the expression of a `type{..}` is another
				// glitch than of one named where a type is written (LSA:13555-13601), by the analysis of expressions
				AnalyzeValueInTypeMacro(Context, Scope, MacroCall, AbstractValue, Result);
				break;
			}
		}
		// A name of the expression is used from the scope of the `type`
		FTypeExpressionScope ValueScope = Scope;
		TOptional<FDefinitionUse> TypeUse;
		if (Scope.UseChecks != nullptr)
		{
			TypeUse.Emplace(*Scope.UseChecks);
			TypeUse->bTypeScope = true;
			ValueScope.UseChecks = &TypeUse.GetValue();
		}
		const FGlitchList* UseGlitches = Scope.UseChecks != nullptr ? Scope.UseChecks->Glitches : nullptr;
		const int32 NumGlitches = (Scope.Glitches != nullptr ? Scope.Glitches->Glitches.Num() : 0) + (UseGlitches != nullptr ? UseGlitches->Glitches.Num() : 0);
		FTypeExpression Value;
		AnalyzeTypeExpression(Context, Project, ValueScope, AbstractValue, Value);
		if (Value.Kind == ETypeExpressionKind::NotHandled && AbstractValue.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved && !Value.Definition.IsNullOrEmpty()
			&& IsBuiltIn(*Value.Definition.Get()) && Value.Definition.Get()->BuiltIn.Get()->Kind == EDefinitionKind::Class && !AbstractValue.HasAttributes()
			&& !IsNameTakenBeforeLookup(Context, static_cast<const VerseInc::CExprIdentifierUnresolved&>(AbstractValue))
			&& IsAccessibleFrom(Context, Project, Value.Definition, Scope.Scope) != EAccessible::NotHandled)
		{
			// A built-in class, each an attribute class, is a value here: as the Class case of AnalyzeIdentifier where the
			// result is used as no type (LSA:13777-13792), and then the macro's. One the scope has no access to is reported
			// by the check of the use as well.
			ReportGlitch(Scope, AbstractValue, VerseLegacy::EDiagnostic::ErrSemantic_IncorrectUseOfAttributeType,
				uLang::CUTF8String("The identifier '%s' is an attribute, not a class", Value.Definition.Get()->BuiltIn.Get()->Name.AsCString()));
			ReportGlitch(Scope, AbstractValue, VerseLegacy::EDiagnostic::ErrSemantic_Unsupported, "type does not yet support subexpressions other than function declarations and 'where' clauses.");
			SetUnknownType(Context, Result);
			break;
		}
		// The unknown type, and a type of no definition that has the unknown type in it
		const bool bUnknown = Value.Kind == ETypeExpressionKind::IsType
			&& (Value.PositiveType == Context.Execute(GlobalTypeQuery, ETypeKind::Unknown) || (Value.Definition.Identity.IsZero() && IsUnknownType(Value.PositiveType)));
		if (Value.Kind == ETypeExpressionKind::NotHandled
			&& (Scope.Glitches != nullptr ? Scope.Glitches->Glitches.Num() : 0) + (UseGlitches != nullptr ? UseGlitches->Glitches.Num() : 0) == NumGlitches)
		{
			// A name that is no type and that the analysis of types does not answer, as built-in data: by the analysis of
			// expressions
			AnalyzeValueInTypeMacro(Context, Scope, MacroCall, AbstractValue, Result);
			break;
		}
		if (Value.Kind == ETypeExpressionKind::NotHandled || bUnknown)
		{
			// TODO: what is not handled after a report; an error is not reported again
			break;
		}
		// TODO: what the value's analysis reports beside it: WarnSemantic_UseOfDeprecatedDefinition of a name, WarnSemantic_DeprecatedOctalLiteral
		ReportGlitch(Scope, AbstractValue, VerseLegacy::EDiagnostic::ErrSemantic_Unsupported, "type does not yet support subexpressions other than function declarations and 'where' clauses.");
		SetUnknownType(Context, Result);
		break;
	}
	default:
		// Every other expression: ErrSemantic_Unsupported, "type does not yet support subexpressions other than function
		// declarations and 'where' clauses.", of one that is no error, by the analysis of expressions
		AnalyzeValueInTypeMacro(Context, Scope, MacroCall, AbstractValue, Result);
		break;
	}
}
PRAGMA_RESTORE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS

// As AnalyzeSubtype of the legacy compiler: `subtype(t)` and those with constraints, as `castable_subtype(t)`
static void AnalyzeSubtype(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, ETypeFormerCall TypeFormer, FTypeExpression& Result)
{
	// The type is made anyway
	ReportTypeFormerBrackets(Scope, Invocation, TypeFormer);
	const Verse::ETypeConstraintFlags ConstraintFlags = GetSubtypeConstraints(TypeFormer);

	FTypeExpression Inner;
	AnalyzeTypeTypes(Context, Project, Scope, *Invocation.GetArgument(), Inner);
	if (Inner.Kind != ETypeExpressionKind::IsType)
	{
		// Not handled
		return;
	}

	// TODO: ErrSemantic_IncompatibleArgument for an attribute class, "expects its argument to be a class" (IsAttributeType)
	ReportSubtypeArgument(Context, Scope, *Invocation.GetArgument(), ConstraintFlags, Inner.NegativeType, TQueryHandle<FType>());
	Result = MakeSubtype(Context, ConstraintFlags, Inner);
}

// As AnalyzeGeneratorTypeFormer of the legacy compiler: `generator(t)`
static void AnalyzeGeneratorTypeFormer(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, FTypeExpression& Result)
{
	// The type is made anyway
	ReportTypeFormerBrackets(Scope, Invocation, ETypeFormerCall::Generator);

	FTypeExpression Element;
	AnalyzeTypeTypes(Context, Project, Scope, *Invocation.GetArgument(), Element);
	if (Element.Kind != ETypeExpressionKind::IsType)
	{
		// Not handled
		return;
	}

	AddTypeOperand(Scope, Element, *Invocation.GetArgument());
	// An array before there were generators
	Result = VerseLegacy::VerseFN::UploadedAtFNVersion::EnableGenerators(GetUploadedAtFNVersion(*Scope.Scope.Get())) ? MakeGeneratorTypeFormer(Context, Element) : MakeArrayTypeFormer(Context, Element);
}

// As IsBuiltIn of AnalyzeInvocation of the legacy compiler (LSA:16359-16372), for a callee that is Word: TypeFormer if no
// definition has the name, as one wins over the built-in predicate. NotHandled where the name is not looked up.
static ETypeFormerCall GetBuiltInCall(IQueryContext& Context, const FTypeExpressionScope& Scope, const uLang::CUTF8String& Word, ETypeFormerCall TypeFormer)
{
	const FOverriddenMembers Members = GetOverriddenMembers(Context, Scope.Scope, Word);
	if (Members.Kind != EOverriddenMembers::None)
	{
		// A member the scope's package sees is a definition of the name, whichever the override links leave
		return Members.Visible.Num() > 0 ? ETypeFormerCall::None : ETypeFormerCall::NotHandled;
	}

	const FIdentifierLookup Lookup = LookupName(Context, Scope.Scope, Word);
	if (Lookup.Kind != EIdentifierLookupKind::Scope)
	{
		return ETypeFormerCall::NotHandled;
	}
	return FoundNothing(Lookup) ? TypeFormer : ETypeFormerCall::None;
}

// Whether ApplyTypeToType of the legacy compiler changes Type: it is `void`, or is made of it (AsIdentityType, SemanticTypeUtils::Transform)
PRAGMA_DISABLE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS
static bool HasVoidPart(FFunctionState* Function, const TQueryHandle<FType>& Type)
{
	if (FindUnknownBound(Function, Type) != nullptr)
	{
		return false;
	}

	const FType& NormalType = *GetNormalType(Type).Get();
	switch (NormalType.Kind)
	{
	case ETypeKind::Void:
		return true;
	case ETypeKind::Array:
		return HasVoidPart(Function, NormalType.As<FArrayType>()->InnerType);
	case ETypeKind::Generator:
		return HasVoidPart(Function, NormalType.As<FGeneratorType>()->InnerType);
	case ETypeKind::Map:
		return HasVoidPart(Function, NormalType.As<FMapType>()->KeyType) || HasVoidPart(Function, NormalType.As<FMapType>()->ValueType);
	case ETypeKind::Pointer:
		return HasVoidPart(Function, NormalType.As<FPointerType>()->NegativeValueType) || HasVoidPart(Function, NormalType.As<FPointerType>()->PositiveValueType);
	case ETypeKind::Reference:
		return HasVoidPart(Function, NormalType.As<FReferenceType>()->NegativeValueType) || HasVoidPart(Function, NormalType.As<FReferenceType>()->PositiveValueType);
	case ETypeKind::Option:
		return HasVoidPart(Function, NormalType.As<FOptionType>()->ValueType);
	case ETypeKind::TypeType:
		return HasVoidPart(Function, NormalType.As<FTypeType>()->NegativeType) || HasVoidPart(Function, NormalType.As<FTypeType>()->PositiveType);
	case ETypeKind::Tuple:
		for (const TQueryHandle<FType>& Element : NormalType.As<FTupleType>()->Elements)
		{
			if (HasVoidPart(Function, Element))
			{
				return true;
			}
		}
		return false;
	case ETypeKind::Function:
		return HasVoidPart(Function, NormalType.As<FFunctionType>()->ParamsType) || HasVoidPart(Function, NormalType.As<FFunctionType>()->ReturnType);
	case ETypeKind::Named:
		return HasVoidPart(Function, NormalType.As<FNamedType>()->ValueType);
	default:
		return false;
	}
}
PRAGMA_RESTORE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS

// Whether Type is a class with no type variable in it: no instance of a parametric class, or one whose arguments are such
// classes or types with no part
static bool IsClassWithNoTypeVariable(const TQueryHandle<FType>& Type)
{
	const auto IsArgumentWithNoTypeVariable = [](const TQueryHandle<FType>& Argument)
	{
		const ETypeKind Kind = GetNormalType(Argument).Get()->Kind;
		return Kind == ETypeKind::False || Kind == ETypeKind::Any || Kind == ETypeKind::Comparable || Kind == ETypeKind::Logic || Kind == ETypeKind::Int
			|| Kind == ETypeKind::Rational || Kind == ETypeKind::Float || Kind == ETypeKind::Char8 || Kind == ETypeKind::Char32 || IsClassWithNoTypeVariable(Argument);
	};
	const FClassType* Class = GetNormalType(Type).Get()->As<FClassType>();
	return Class != nullptr && !Class->TypeVariableSubstitutions.ContainsByPredicate([&IsArgumentWithNoTypeVariable](const FTypeVariableSubstitution& Substitution)
	{
		return !IsArgumentWithNoTypeVariable(Substitution.NegativeType) || !IsArgumentWithNoTypeVariable(Substitution.PositiveType);
	});
}

// Whether InstantiateTypeParameter takes Bound, the bound of the type variable of an explicit type parameter: no lower bound, and
// an upper bound that is `any`, `comparable` or a class with no type variable in it
static bool IsTypeParameterBoundHandled(const FTypeType& Bound)
{
	if (GetNormalType(Bound.NegativeType).Get()->Kind != ETypeKind::False)
	{
		return false;
	}
	const FType& UpperBound = *GetNormalType(Bound.PositiveType).Get();
	if (UpperBound.Kind == ETypeKind::Class)
	{
		return IsClassWithNoTypeVariable(Bound.PositiveType);
	}
	return UpperBound.Kind == ETypeKind::Any || UpperBound.Kind == ETypeKind::Comparable;
}

// As SemanticTypeUtils::Instantiate for the two type variables `t` and `u` of Param, an explicit type parameter `t:type` (AnalyzeParam),
// and the constraint of Argument to the parameter's type (ConstrainTypeToType in AnalyzeInvocation). Adds what each variable is in the
// instance. False if not handled.
static bool InstantiateTypeParameter(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const FFunctionParam& Param, const FTypeExpression& Argument,
	FTypeVariableSubstitutionList& Substitutions)
{
	// What flows into a flow type is met or joined with its child: each a question of its own
	const uint32 UploadedAtFNVersion = GetUploadedAtFNVersion(*Scope.Scope.Get());
	const auto MeetTypes = [&Context, &Project, &Scope, UploadedAtFNVersion](const TQueryHandle<FType>& Type1, const TQueryHandle<FType>& Type2)
	{
		FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
		return Meet(Relation, Type1, Type2);
	};
	const auto JoinTypes = [&Context, &Project, &Scope, UploadedAtFNVersion](const TQueryHandle<FType>& Type1, const TQueryHandle<FType>& Type2)
	{
		FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
		return Join(Relation, Type1, Type2);
	};

	const TQueryHandle<FTypeVariableType>& TypeVariable = Param.ImplicitParam;
	const TQueryHandle<FTypeVariableType>& NegativeTypeVariable = TypeVariable.Get()->NegativeTypeVariable;
	const FTypeType* Bound = GetNormalType(TypeVariable.Get()->NegativeType).Get()->As<FTypeType>();
	const FTypeType* NegativeBound = GetNormalType(NegativeTypeVariable.Get()->NegativeType).Get()->As<FTypeType>();
	if (Bound == nullptr || NegativeBound == nullptr || !IsTypeParameterBoundHandled(*Bound))
	{
		// TODO: a lower bound, and an upper bound with a type in it: it is what the flow types start from
		// (FlowTypeVariableSubsitutions), with the type variables it names substituted
		return false;
	}
	const bool bBoundIsType = GetNormalType(Bound->PositiveType).Get()->Kind == ETypeKind::Any;
	const bool bConstraints = GetNormalType(Param.NegativeType).Get()->As<FTypeType>()->Constraints != Verse::ETypeConstraintFlags::None;
	if ((Scope.bSuperType || Scope.bAttribute) && (!bBoundIsType || bConstraints))
	{
		// The class of the bound, and a type variable that class bounds, are within the bound whatever super types the
		// classes have. Of a class written with no super type: the signature of the function is in no ring of types through
		// the super types of the bound.
		const FClassType* BoundClass = GetNormalType(Bound->PositiveType).Get()->As<FClassType>();
		EClassDefinitionKind BoundClassKind = EClassDefinitionKind::Class;
		const VerseInc::CExprMacroCall* BoundClassMacro = BoundClass != nullptr && BoundClass->TypeVariableSubstitutions.IsEmpty() && !BoundClass->Definition.Declaration.Identity.IsZero()
			&& BoundClass->Definition.Declaration.Get()->Kind != EDeclarationKind::Function
			? GetClassMacroCall(Context, *BoundClass->Definition.Declaration.Get(), BoundClassKind) : nullptr;
		const auto IsBoundItself = [&Context, &Scope, BoundClass](const TQueryHandle<FType>& Type)
		{
			const TQueryHandle<FType> Stripped = StripKnownTypeVariables(Context, Scope.Function, GetNormalType(Type));
			const FClassType* Class = Stripped.Identity.IsZero() ? nullptr : Stripped.Get()->As<FClassType>();
			return Class != nullptr && Class->Definition == BoundClass->Definition && Class->TypeVariableSubstitutions.IsEmpty();
		};
		if (bConstraints || !Scope.bSuperType || BoundClassMacro == nullptr || BoundClassMacro->Clauses().Num() != 1 || !IsBoundItself(Argument.NegativeType)
			|| !IsBoundItself(Argument.PositiveType))
		{
			// TODO: in a super type the legacy compiler checks the argument by the super types and the attributes the classes
			// have when it comes to it, the class of the super type among them (LSA:16997-17001). And a bound whose class has
			// super types: the signature of the function is an error where they come back to it, by the order of its work.
			return false;
		}
	}
	// As ApplyTypeToType of the type of the argument before it is constrained (ConstrainTypeToType, LSA:24031): `void` in
	// it is `true`
	TQueryHandle<FType> ArgumentNegativeType = Argument.NegativeType;
	TQueryHandle<FType> ArgumentPositiveType = Argument.PositiveType;
	if (HasVoidPart(Scope.Function, Argument.NegativeType) || HasVoidPart(Scope.Function, Argument.PositiveType))
	{
		FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
		TQueryHandle<FType> AppliedType;
		if (!ApplyTypeToType(Relation, Scope.Scope, Context.Execute(TypeTypeQuery, Argument.NegativeType, Argument.PositiveType, Verse::ETypeConstraintFlags::None), AppliedType))
		{
			return false;
		}
		const FTypeType* AppliedTypeType = AppliedType.Get()->As<FTypeType>();
		check(AppliedTypeType != nullptr);
		ArgumentNegativeType = AppliedTypeType->NegativeType;
		ArgumentPositiveType = AppliedTypeType->PositiveType;
	}
	if (const FClassType* BoundClass = GetNormalType(Bound->PositiveType).Get()->As<FClassType>(); BoundClass != nullptr && !BoundClass->TypeVariableSubstitutions.IsEmpty())
	{
		const auto IsInstanceOfBoundClass = [&Scope, BoundClass](const TQueryHandle<FType>& Type)
		{
			const FClassType* Class = FindUnknownBound(Scope.Function, Type) != nullptr ? nullptr : GetNormalType(Type).Get()->As<FClassType>();
			return Class != nullptr && Class->Definition == BoundClass->Definition;
		};
		if (IsInstanceOfBoundClass(ArgumentNegativeType) || IsInstanceOfBoundClass(ArgumentPositiveType))
		{
			// TODO: an argument that is an instance of the parametric class the bound is an instance of: the meet of the two
			// is the bound where each is a subtype of the other (MeetImpl), which the super types of their arguments say
			return false;
		}
	}

	// As FlowTypeVariableSubsitutions: each variable gets a negative and a positive flow type, and its negative bound flows into
	// them. Of each flow type its child is kept. The bound of `u` is `type(.., t)`, where the negative flow type of `t` is put for `t`.
	const TQueryHandle<FType> AnyType = Context.Execute(GlobalTypeQuery, ETypeKind::Any);
	const TQueryHandle<FType> FalseType = Context.Execute(GlobalTypeQuery, ETypeKind::False);
	const TQueryHandle<FType> NegativeOfT = MeetTypes(AnyType, Bound->PositiveType);
	const TQueryHandle<FType> PositiveOfT = JoinTypes(FalseType, Bound->NegativeType);
	const TQueryHandle<FType> PositiveOfU = JoinTypes(FalseType, NegativeBound->NegativeType);
	if (NegativeOfT.Identity.IsZero() || PositiveOfT.Identity.IsZero() || PositiveOfU.Identity.IsZero())
	{
		// TODO: what Meet and Join do not handle
		return false;
	}
	const TQueryHandle<FType> NegativeOfU = MeetTypes(AnyType, NegativeOfT);

	// As Compose with ExplicitTypeVariableSubsitutions: `t` is the negative flow type of `u` and the positive one of `t`. The
	// parameter's type `type(u, u)` is then of the positive one of `u` and the negative one of `t`, and the argument constrained to
	// it flows over their flow edges: its negative type into the negative one of `u`, its positive type into the positive one of `t`.
	// A type variable with no known bound that is in the argument has been constrained as the Type case of MatchImpl does here
	// (AnalyzeTypeIdentifier).
	// An argument that is an error is of the unknown type and no type type: it is constrained to anything, and nothing flows
	// (the CUnknownType case of MatchImpl)
	const bool bErrorArgument = Argument.NegativeType == Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
	FTypeVariableSubstitution Substitution;
	Substitution.TypeVariable = TypeVariable;
	if (NegativeOfU.Identity.IsZero() || bErrorArgument)
	{
		Substitution.NegativeType = NegativeOfU;
	}
	else if (bBoundIsType)
	{
		Substitution.NegativeType = MeetTypes(NegativeOfU, ArgumentNegativeType);
	}
	else
	{
		// An argument within the bound is its meet with it. The super types of a class are not read to know a type: whether the
		// argument is within the bound is checked where the names are (RequireTypeArgumentsInBounds), and the instance of one
		// that is not is of the argument as written.
		Substitution.NegativeType = ArgumentNegativeType;
	}
	Substitution.PositiveType = bErrorArgument ? PositiveOfT : JoinTypes(PositiveOfT, ArgumentPositiveType);
	if (Substitution.NegativeType.Identity.IsZero() || Substitution.PositiveType.Identity.IsZero())
	{
		// TODO: what Meet and Join do not handle
		return false;
	}
	Substitutions.Substitutions.Add(MoveTemp(Substitution));

	// `u` is the negative flow type of `t` and the positive one of `u`, which the argument does not flow into: this is what they are
	// when the type expression has been analyzed. In the legacy compiler what is analyzed after it with the instance can flow into them.
	FTypeVariableSubstitution NegativeSubstitution;
	NegativeSubstitution.TypeVariable = NegativeTypeVariable;
	NegativeSubstitution.NegativeType = NegativeOfT;
	NegativeSubstitution.PositiveType = PositiveOfU;
	Substitutions.Substitutions.Add(MoveTemp(NegativeSubstitution));
	return true;
}

// The arguments of Invocation: one, or those of a tuple
static TArray<const VerseInc::CExpressionBase*> GetCallArguments(const VerseInc::CExprInvocation& Invocation)
{
	TArray<const VerseInc::CExpressionBase*> ArgumentNodes;
	const VerseInc::CExpressionBase& Argument = *Invocation.GetArgument();
	if (Argument.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(Argument).GetSubExprs())
		{
			ArgumentNodes.Add(SubExpr.Get());
		}
	}
	else
	{
		ArgumentNodes.Add(&Argument);
	}
	return ArgumentNodes;
}

// Whether Definition is a built-in function each parameter of which is an explicit type parameter and that returns a type
// of types: `weak_map(t:subtype(comparable), u:type)`
static bool IsBuiltInTypeFunction(const FDefinition& Definition)
{
	if (!IsBuiltIn(Definition))
	{
		return false;
	}
	const FBuiltInDefinition& BuiltIn = *Definition.BuiltIn.Get();
	if (BuiltIn.Kind != EDefinitionKind::Function || BuiltIn.Signature.FunctionType.IsNullOrEmpty() || BuiltIn.Signature.Params.IsEmpty()
		|| GetNormalType(BuiltIn.Signature.FunctionType.Get()->ReturnType).Get()->Kind != ETypeKind::TypeType)
	{
		return false;
	}
	for (const TQueryHandle<FBuiltInDefinition>& Param : BuiltIn.Signature.Params)
	{
		if (Param.Get()->ImplicitParam.IsNullOrEmpty())
		{
			return false;
		}
	}
	return true;
}

// Whether Function, a function of the source, is written `F()`: no parameter, and no extension method
static bool IsWrittenWithNoParameter(const FDefinition& Function)
{
	const VerseInc::CExpressionBase* Node = Function.Node.Get();
	const VerseInc::CExpressionBase* Element = Node != nullptr && Node->GetNodeType() == VerseInc::EAstNodeType::Definition
		? static_cast<const VerseInc::CExprDefinition&>(*Node).Element().Get() : nullptr;
	if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
	{
		return false;
	}
	const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Element);
	const VerseInc::CExpressionBase* Callee = Invocation.GetCallee().Get();
	return Callee != nullptr && Callee->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved
		&& !static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Callee).Context() && GetCallArguments(Invocation).IsEmpty();
}

// As ResolveOverloadedCallee and ResolveOverloads (LSA:16049-16094, 16165-16226) of a call where a type is written whose
// callee means Overloads, two or more definitions: the function whose parameters the type of the argument matches. Null if
// not handled. OutInProgress: the functions whose signature is in progress, which are no overloads.
// TODO: the arguments are analyzed here for their type and again by the call once its function is known, so calls of such
// names nested in arguments double the work at each level
static TQueryHandle<FDefinition> ResolveOverloadedTypeCallee(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope,
	const VerseInc::CExprInvocation& Invocation, TConstArrayView<TQueryHandle<FDefinition>> Overloads, TArray<TQueryHandle<FDefinition>>& OutInProgress)
{
	// What the definition the expression is in names has each function of the name only where the name means functions
	// alone (ProjectTypeDependenciesQuery), and GetRingUse is asked of what it names
	TArray<EDefinitionKind> Kinds;
	if (!GetSeveralDefinitionKinds(Context, Overloads, Kinds) || Kinds.ContainsByPredicate([](EDefinitionKind Kind) { return Kind != EDefinitionKind::Function; }))
	{
		// TODO: a type among the functions, which the call is of where no function matches (_TypeOverload, LSA:16801-16808);
		// data, an enumeration and any other definition among them
		return {};
	}

	const TQueryHandle<FType> UnknownType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
	const uint32 UploadedAtFNVersion = GetUploadedAtFNVersion(*Scope.Scope.Get());

	// The type of the parameters of each function, instantiated: nothing has flowed into its type variables (Instantiate)
	const bool bHasArguments = !GetCallArguments(Invocation).IsEmpty();
	TArray<TQueryHandle<FType>> ParamsTypes;
	for (const TQueryHandle<FDefinition>& Overload : Overloads)
	{
		const FDefinition& Function = *Overload.Get();
		if (!IsSourceMember(Function) || Function.Kind != EDeclarationKind::Function || !IsModuleOrSnippet(*Function.Scope.Get()))
		{
			// TODO: a built-in function; a method
			return {};
		}
		if (bHasArguments && IsWrittenWithNoParameter(Function))
		{
			// Its parameters are the empty tuple as it is written, and nothing more is read of it: the call may be in its body
			ParamsTypes.Add(Context.Execute(TupleTypeQuery, FTypeList(), 0));
			continue;
		}
		const ERingUse RingUse = GetRingUse(Context, Project, Scope, Overload);
		if (RingUse == ERingUse::Closes)
		{
			// As Instantiate of a function whose signature is in progress (LSA:23816-23826), which ResolveOverloads leaves
			// out (LSA:16058-16062): by the ring the use closes, not by which signature is analyzed first
			OutInProgress.Add(Overload);
			ParamsTypes.Add(TQueryHandle<FType>());
			continue;
		}
		if (RingUse != ERingUse::None)
		{
			// TODO: a function in a ring through a body or with data
			return {};
		}
		const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Overload).Get();
		if (Signature.ExtensionFieldAccessorKind != EExtensionFieldAccessorKind::Function)
		{
			// TODO: an extension method, which is matched with the arguments CreateExtensionArgument makes (LSA:16064-16072)
			return {};
		}
		if (Signature.HasParams() && Signature.Params.IsEmpty())
		{
			ParamsTypes.Add(Context.Execute(TupleTypeQuery, FTypeList(), 0));
			continue;
		}
		if (Signature.Kind != EFunctionSignatureKind::HasSignature || Signature.PositiveType.Get()->TypeVariables.Num() != 2 * Signature.Params.Num()
			|| Signature.Params.ContainsByPredicate([](const FFunctionParam& Param)
				{
					return Param.ImplicitParam.IsNullOrEmpty() || GetNormalType(Param.NegativeType).Get()->As<FTypeType>()->Constraints != Verse::ETypeConstraintFlags::None;
				}))
		{
			// TODO: a function with a parameter that is no type parameter or with a `where`, whose instance has flow types
			// of the analysis; a type parameter with constraints, which the argument has as the literal it is; a function
			// with no return type that has parameters, whose type is not in its signature; a signature that is not handled
			return {};
		}
		FTypeExpression NoArgument;
		SetUnknownType(Context, NoArgument);
		FTypeVariableSubstitutionList Substitutions;
		for (const FFunctionParam& Param : Signature.Params)
		{
			if (!InstantiateTypeParameter(Context, Project, Scope, Param, NoArgument, Substitutions))
			{
				return {};
			}
		}
		FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
		const TQueryHandle<FType> ParamsType = Substitute(Relation, Signature.PositiveType.Get()->ParamsType, ETypePolarity::Negative, Substitutions.Substitutions);
		if (ParamsType.IsNullOrEmpty())
		{
			// TODO: what Substitute does not handle
			return {};
		}
		ParamsTypes.Add(ParamsType);
	}

	// The type the argument has as a value: of each argument that is a type the type of that one type, with no
	// constraints, which no parameter above asks for. Nothing is reported or kept of the arguments here: the call
	// analyzes them once its function is known.
	FTypeExpressionScope ArgumentScope = Scope;
	ArgumentScope.Glitches = nullptr;
	ArgumentScope.UseChecks = nullptr;
	ArgumentScope.Values = nullptr;
	ArgumentScope.MapKeys = nullptr;
	ArgumentScope.Operands = nullptr;
	ArgumentScope.BodyFunctionUses = nullptr;
	TArray<int32, TInlineAllocator<4>> NumEarlyUses;
	for (const FFunctionState* Function = Scope.Function; Function != nullptr; Function = Function->Enclosing)
	{
		NumEarlyUses.Add(Function->EarlyUses.Num());
	}
	FTypeList ArgumentTypes;
	bool bArgumentsHandled = true;
	for (const VerseInc::CExpressionBase* ArgumentNode : GetCallArguments(Invocation))
	{
		FTypeExpression Argument;
		AnalyzeTypeExpression(Context, Project, ArgumentScope, *ArgumentNode, Argument);
		if (Argument.Kind != ETypeExpressionKind::IsType || Argument.NegativeType == UnknownType || Argument.PositiveType == UnknownType)
		{
			// TODO: an argument that is no type, by the type its value has; one that is an error, which matches every
			// function (LSA:16227-16232)
			bArgumentsHandled = false;
			break;
		}
		ArgumentTypes.Types.Add(Context.Execute(TypeTypeQuery, Argument.NegativeType, Argument.PositiveType, Verse::ETypeConstraintFlags::None));
	}
	int32 FunctionIndex = 0;
	for (FFunctionState* Function = Scope.Function; Function != nullptr; Function = Function->Enclosing)
	{
		Function->EarlyUses.SetNum(NumEarlyUses[FunctionIndex++], EAllowShrinking::No);
	}
	if (!bArgumentsHandled)
	{
		return {};
	}
	TQueryHandle<FType> ArgumentsType;
	if (Invocation.GetArgument()->GetNodeType() != VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		ArgumentsType = ArgumentTypes.Types[0];
	}
	else
	{
		const int32 NumArguments = ArgumentTypes.Types.Num();
		ArgumentsType = Context.Execute(TupleTypeQuery, MoveTemp(ArgumentTypes), NumArguments);
	}

	// Gather the list of overloads that match the provided arguments
	TQueryHandle<FDefinition> ResolvedOverload;
	int32 NumResolvedOverloads = 0;
	for (int32 Index = 0; Index < Overloads.Num(); ++Index)
	{
		if (ParamsTypes[Index].IsNullOrEmpty())
		{
			continue;
		}
		FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
		switch (Matches(Relation, ArgumentsType, ParamsTypes[Index]))
		{
		case ESubtype::Yes:
			ResolvedOverload = Overloads[Index];
			++NumResolvedOverloads;
			break;
		case ESubtype::No:
			break;
		case ESubtype::NotHandled:
		default:
			return {};
		}
	}
	if (NumResolvedOverloads != 1)
	{
		// TODO: no function matches (ErrSemantic_IncompatibleArgument, with the functions of other modules that would,
		// LSA:16233-16316) and more than one does (ErrSemantic_AmbiguousOverload, LSA:16318-16327)
		return {};
	}
	return ResolvedOverload;
}

// The part of AnalyzeParametricTypeInstance that is before the arguments
FParametricTypeCall GetParametricTypeCall(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation)
{
	FParametricTypeCall Call;

	const VerseInc::CExpressionBase& Callee = *Invocation.GetCallee();
	if (Callee.GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved || Invocation._CallsiteBracketStyle == VerseInc::CExprInvocation::EBracketingStyle::SquareBrackets)
	{
		// TODO: a callee that is no identifier, and a call that may fail (AnalyzeInvocation)
		return Call;
	}
	const VerseInc::CExprIdentifierUnresolved& Identifier = static_cast<const VerseInc::CExprIdentifierUnresolved&>(Callee);
	if (Identifier.HasAttributes())
	{
		// TODO: attributes on the callee (MaybeAppendAttributesNotAllowedError)
		return Call;
	}
	Call.bCalleeLookedUp = true;
	const EOverriddenMembers Members = GetOverriddenMembers(Context, Scope.Scope, Identifier);
	if (Members != EOverriddenMembers::None)
	{
		// Methods of which one may override another: a method as the callee, below, whichever of them the override links
		// leave. A link reads the signatures of the methods of the name, and the call may be in one.
		// TODO: any other members of a class (AnalyzeOverriddenMemberIdentifier)
		Call.bMethod = Members == EOverriddenMembers::Methods;
		return Call;
	}

	// A function written in the body the root is in is a definition of the scope the root is written in
	// (CreateFunction, LSA:9859): no scope of the queries has it
	FIdentifierLookup Lookup;
	TQueryHandle<FDefinition> BodyFunction;
	const EBodyFunctionUse BodyFunctionUse = FindBodyFunction(Context, Scope, Identifier, BodyFunction);
	if (BodyFunctionUse == EBodyFunctionUse::Function)
	{
		const VerseInc::CExpressionBase* BodyFunctionNode = BodyFunction.Get()->Node.Get();
		check(BodyFunctionNode != nullptr && BodyFunctionNode->GetNodeType() == VerseInc::EAstNodeType::Definition);
		const VerseInc::CExprDefinition& BodyFunctionDefinition = static_cast<const VerseInc::CExprDefinition&>(*BodyFunctionNode);
		if (BodyFunctionDefinition.ValueDomain() || !BodyFunctionDefinition.Value() || BodyFunction.Get()->bVar || BodyFunction.Get()->bLive
			|| (BodyFunctionDefinition.Value()->GetNodeType() == VerseInc::EAstNodeType::MacroCall
				&& GetDefinitionMacro(Context, static_cast<const VerseInc::CExprMacroCall&>(*BodyFunctionDefinition.Value())) != EDefinitionMacro::None))
		{
			// TODO: a function with a return type, which is no type (ErrSemantic_ExpectedType after what the call reports),
			// and one whose body is a class, struct, interface, enum, union or module
			return Call;
		}
		Lookup.Resolved.Kind = EResolvedKind::Definition;
		Lookup.Resolved.Definition = BodyFunction;
		if (Scope.BodyFunctionUses != nullptr)
		{
			Scope.BodyFunctionUses->AddUnique(&Identifier);
		}
	}
	else if (BodyFunctionUse == EBodyFunctionUse::None)
	{
		Lookup = LookupIdentifier(Context, Scope.Scope, Identifier);
	}
	if (BodyFunctionUse == EBodyFunctionUse::NotHandled || Lookup.Kind != EIdentifierLookupKind::Scope)
	{
		// TODO: a callee whose qualifier or context is not handled (LookupIdentifier), and a method (AnalyzeInvocation)
		return Call;
	}

	FResolvedIdentifier Resolved = Lookup.Resolved;
	if (Resolved.Kind == EResolvedKind::MoreThanOne)
	{
		// The function the call chooses is what the callee means
		const TQueryHandle<FDefinition> ResolvedOverload = ResolveOverloadedTypeCallee(Context, Project, Scope, Invocation, Lookup.Resolved.Definitions, Call.OverloadsInProgress);
		if (ResolvedOverload.IsNullOrEmpty())
		{
			return Call;
		}
		Resolved.Kind = EResolvedKind::Definition;
		Resolved.Definition = ResolvedOverload;
	}
	if (Resolved.Kind == EResolvedKind::Definition && IsSourceMember(*Resolved.Definition.Get()) && Resolved.Definition.Get()->Kind == EDeclarationKind::TypeDefinition)
	{
		Call.bType = true;
		return Call;
	}
	if (Resolved.Kind == EResolvedKind::Definition && IsBuiltInTypeFunction(*Resolved.Definition.Get()))
	{
		Call.bBuiltInTypeFunction = true;
		Call.Function = Resolved.Definition;
		Call.Arguments = GetCallArguments(Invocation);
		Call.bWrongArgumentCount = Call.Arguments.Num() != Resolved.Definition.Get()->BuiltIn.Get()->Signature.Params.Num();
		return Call;
	}
	if (Resolved.Kind == EResolvedKind::Definition && IsSourceMember(*Resolved.Definition.Get()) && Resolved.Definition.Get()->Kind == EDeclarationKind::Data
		&& IsModuleOrSnippet(*Resolved.Definition.Get()->Scope.Get()))
	{
		Call.bData = true;
		Call.Function = Resolved.Definition;
		return Call;
	}
	if (Resolved.Kind != EResolvedKind::Definition || !IsSourceMember(*Resolved.Definition.Get()) || Resolved.Definition.Get()->Kind != EDeclarationKind::Function)
	{
		// TODO: any other built-in function, overloaded functions, a call of a parameter or type variable, of data of a
		// class, and what is no function (ErrSemantic_ExpectedType)
		return Call;
	}
	if (Resolved.Definition.Get()->Scope.Get()->Kind == EScopeKind::Class)
	{
		// TODO: a method as the callee, which is no type (ErrSemantic_ExpectedType), and in a signature that its own depends
		// on an error, ErrSemantic_Unimplemented, "The signature of function `M` depends on itself.". Its signature is not
		// asked for: of `M(X:M(int)):int`, or of two methods that name each other, that is a ring of queries, and
		// GetRingUse does not look for one among the members of a class
		Call.bMethod = true;
		return Call;
	}
	const ERingUse RingUse = GetRingUse(Context, Project, Scope, Resolved.Definition);
	if (RingUse != ERingUse::None)
	{
		// TODO: a ring that has data, and one through the body of a function with no return type (AnalyzeTypeIdentifier)
		Call.bDependsOnItself = RingUse == ERingUse::Closes;
		Call.bRingHasData = RingUse == ERingUse::HasData;
		Call.bRingThroughBody = RingUse == ERingUse::ThroughBody;
		Call.Function = Resolved.Definition;
		return Call;
	}

	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Resolved.Definition).Get();
	if (Signature.Kind == EFunctionSignatureKind::MadeOfItself)
	{
		Call.bMadeOfItself = true;
		Call.Function = Resolved.Definition;
		return Call;
	}
	const bool bBodyIsType = BodyFunctionUse == EBodyFunctionUse::Function || GetReturnTypeBody(Context, *Resolved.Definition.Get()) != nullptr;
	if (Signature.Kind != EFunctionSignatureKind::HasSignature || (!Signature.bParametricTypeScope && !bBodyIsType))
	{
		// TODO: a function that is not handled
		Call.bUsedInBody = Signature.Kind == EFunctionSignatureKind::UsedInBody;
		const VerseInc::CExpressionBase* Node = Resolved.Definition.Get()->Node.Get();
		if (Signature.Kind == EFunctionSignatureKind::HasSignature && Node != nullptr && Node->GetNodeType() == VerseInc::EAstNodeType::Definition
			&& static_cast<const VerseInc::CExprDefinition&>(*Node).ValueDomain())
		{
			Call.bFunction = true;
			Call.Function = Resolved.Definition;
		}
		return Call;
	}

	TArray<const VerseInc::CExpressionBase*> ArgumentNodes = GetCallArguments(Invocation);
	Call.bParametricType = true;
	Call.bWrongArgumentCount = ArgumentNodes.Num() != Signature.Params.Num();
	Call.Function = Resolved.Definition;
	Call.Arguments = MoveTemp(ArgumentNodes);
	return Call;
}

// The type Type, what an identifier in type position denotes, has as a value. False if not handled.
static bool GetTypeIdentifierValueType(IQueryContext& Context, const FTypeExpression& Type, TQueryHandle<FType>& OutType)
{
	if (Type.Kind != ETypeExpressionKind::IsType || Type.Definition.IsNullOrEmpty() || !IsBuiltIn(*Type.Definition.Get())
		|| Type.Definition.Get()->BuiltIn.Get()->Kind != EDefinitionKind::TypeAlias)
	{
		// TODO: any other expression, and a class, whose type of types has the constraints the class satisfies
		return false;
	}

	// As CTypeAlias::GetTypeType (TypeAlias.h:82-93): the type of types of the one type, with no constraints of a type that
	// is no class, type variable or unknown type and has no type in it
	const ETypeKind AliasedKind = GetNormalType(Type.PositiveType).Get()->Kind;
	const bool bNoConstraints = AliasedKind == ETypeKind::Any || AliasedKind == ETypeKind::Comparable || AliasedKind == ETypeKind::Logic || AliasedKind == ETypeKind::Int
		|| AliasedKind == ETypeKind::Rational || AliasedKind == ETypeKind::Float || AliasedKind == ETypeKind::Char8 || AliasedKind == ETypeKind::Char32;
	if (!bNoConstraints)
	{
		// TODO: the constraints of an alias of a type with a type in it (CTypeAlias::_Constraints); `false`, `true` and
		// `void`, which the legacy compiler analyzes as the values they also are
		return false;
	}
	OutType = Context.Execute(TypeTypeQuery, Type.NegativeType, Type.PositiveType, Verse::ETypeConstraintFlags::None);
	return true;
}

// The type Type has as a value where it is what a type former, a call or the name of a type denotes, Node,
// and is one type: the type of that one type. The constraints the type has as a literal are left out, which change nothing
// of how the type of the one type is written (CTypeType::AsCodeRecursive). False if not handled.
static bool GetTypeLiteralValueType(IQueryContext& Context, const FTypeExpressionScope& Scope, const FTypeExpression& Type, const VerseInc::CExpressionBase& Node, TQueryHandle<FType>& OutType)
{
	const TQueryHandle<FType> UnknownType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
	if (Type.Kind != ETypeExpressionKind::IsType || Type.NegativeType == UnknownType || Type.PositiveType == UnknownType)
	{
		return false;
	}
	for (const FFunctionState* Function = Scope.Function; Function != nullptr; Function = Function->Enclosing)
	{
		for (const FFunctionTypeVariable& TypeVariable : Function->TypeVariables)
		{
			if (!TypeVariable.NegativeType.Identity.IsZero())
			{
				// TODO: a type that may have in it a type variable of a `where` whose bounds are not known yet, which has no
				// content to write it by
				return false;
			}
		}
	}
	const VerseInc::EAstNodeType NodeType = Node.GetNodeType();
	if (NodeType == VerseInc::EAstNodeType::Identifier_Unresolved)
	{
		if (Type.Definition.IsNullOrEmpty() || (IsBuiltIn(*Type.Definition.Get()) && Type.Definition.Get()->BuiltIn.Get()->Kind != EDefinitionKind::TypeAlias))
		{
			// TODO: any other built-in definition
			return false;
		}
	}
	else if (NodeType != VerseInc::EAstNodeType::Invoke_ArrayFormer && NodeType != VerseInc::EAstNodeType::Invoke_MapFormer && NodeType != VerseInc::EAstNodeType::Invoke_OptionFormer
		&& NodeType != VerseInc::EAstNodeType::Invoke_Arrow && NodeType != VerseInc::EAstNodeType::Invoke_Invocation)
	{
		// TODO: `type{..}` and any other expression
		return false;
	}
	const TQueryHandle<FType> PositiveType = GetNormalType(Type.PositiveType);
	const ETypeKind PositiveKind = PositiveType.Get()->Kind;
	if (!IsSingleType(Context, GetNormalType(Type.NegativeType), PositiveType) || PositiveKind == ETypeKind::False || PositiveKind == ETypeKind::True || PositiveKind == ETypeKind::Map
		|| HasVoidPart(Scope.Function, Type.PositiveType))
	{
		// TODO: a range of types (`subtype(c)`); `false`, `true` and `void`, which the legacy compiler analyzes as the values
		// they also are; a map, where `weak_map(k, v)` is a value of more constraints than the type has as a literal
		return false;
	}
	OutType = Context.Execute(TypeTypeQuery, Type.NegativeType, Type.PositiveType, Verse::ETypeConstraintFlags::None);
	return !IsCodeNotHandled(Context, OutType);
}

// Whether Node is a call of a function with type variables whose body is a type expression, which denotes what the body
// does with the arguments put in
static bool IsTypeFunctionCall(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node)
{
	if (Node.GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
	{
		return false;
	}
	const FParametricTypeCall Call = GetParametricTypeCall(Context, Project, Scope, static_cast<const VerseInc::CExprInvocation&>(Node));
	if (!Call.bParametricType)
	{
		return false;
	}
	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Call.Function).Get();
	return Signature.Kind == EFunctionSignatureKind::HasSignature && !Signature.bParametricTypeScope && Signature.Params.Num() > 0;
}

// As ConstrainExpressionToType of AnalyzeInvocation (LSA:16998-17002) for a call of Call.Function, a parametric type, that
// has not one argument for each parameter: the one argument, or the tuple of them, is no value of the type of the
// parameters, and nothing flows into the instance
static void AnalyzeWrongTypeArgumentCount(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation,
	const FParametricTypeCall& Call, const FFunctionSignature& Signature, FTypeExpression& Result)
{
	// The type the argument has as a value. One that is an error, or a tuple with one, is not reported (IsUnknownType, LSA:24044).
	const TQueryHandle<FType> UnknownType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
	bool bErrorArgument = false;
	bool bNotHandled = false;
	FTypeList GivenTypes;
	for (const VerseInc::CExpressionBase* ArgumentNode : Call.Arguments)
	{
		FTypeExpression ArgumentType;
		AnalyzeTypeExpression(Context, Project, Scope, *ArgumentNode, ArgumentType);
		TQueryHandle<FType> GivenType;
		if (ArgumentType.Kind == ETypeExpressionKind::IsType && ArgumentType.PositiveType == UnknownType)
		{
			bErrorArgument = true;
		}
		else if (IsTypeFunctionCall(Context, Project, Scope, *ArgumentNode))
		{
			// TODO: the two types such a call denotes are made of the flow types of the instance, and the legacy compiler
			// writes both (`type([]int, []int)`)
			bNotHandled = true;
		}
		else if ((ArgumentNode->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved && GetTypeIdentifierValueType(Context, ArgumentType, GivenType))
			|| GetTypeLiteralValueType(Context, Scope, ArgumentType, *ArgumentNode, GivenType))
		{
			GivenTypes.Types.Add(GivenType);
		}
		else
		{
			// TODO: an argument that is no type, and what is not handled
			bNotHandled = true;
		}
	}
	if (bNotHandled)
	{
		return;
	}

	// Each parameter, instantiated as for an argument that is an error: nothing flows into its type variables
	FTypeExpression NoArgument;
	SetUnknownType(Context, NoArgument);
	FTypeVariableSubstitutionList Substitutions;
	for (const FFunctionParam& Param : Signature.Params)
	{
		if (!InstantiateTypeParameter(Context, Project, Scope, Param, NoArgument, Substitutions))
		{
			return;
		}
	}

	if (!bErrorArgument)
	{
		FTypeRelationContext Relation{Context, Project, GetUploadedAtFNVersion(*Scope.Scope.Get()), Scope.Function};
		const TQueryHandle<FType> ExpectedType = Substitute(Relation, Signature.PositiveType.Get()->ParamsType, ETypePolarity::Negative, Substitutions.Substitutions);
		const VerseInc::CExpressionBase& Argument = *Invocation.GetArgument();
		if (ExpectedType.IsNullOrEmpty() || !HasVstNode(Argument))
		{
			// TODO: what Substitute does not handle, and an argument with no place
			return;
		}
		const int32 NumGivenTypes = GivenTypes.Types.Num();
		const TQueryHandle<FType> GivenType = NumGivenTypes == 1 ? GivenTypes.Types[0] : TQueryHandle<FType>(Context.Execute(TupleTypeQuery, MoveTemp(GivenTypes), NumGivenTypes));
		ReportGlitch(Scope, Argument, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
			uLang::CUTF8String("This function parameter expects a value of type %s, but this argument is an incompatible value of type %s.", AsCode(Context, *ExpectedType.Get()).AsCString(),
				AsCode(Context, *GivenType.Get()).AsCString()));
	}

	if (!Signature.bParametricTypeScope)
	{
		// The function is no class: of a call that is an error, what its body denotes is not read
		SetUnknownType(Context, Result);
		return;
	}

	// The type type the function returns, of its class or union with these for its type variables
	FTypeDefinition ClassDefinition;
	ClassDefinition.Declaration = Call.Function;
	ClassDefinition.ClassName = GetFunctionBodyMacroName(Call.Function.Get()->Name, Signature.Params);
	Result.Kind = ETypeExpressionKind::IsType;
	if (GetUnionMacroCall(Context, *Call.Function.Get()) != nullptr)
	{
		Result.NegativeType = Context.Execute(UnionTypeQuery, ClassDefinition, true, Substitutions);
		Result.PositiveType = Context.Execute(UnionTypeQuery, ClassDefinition, false, Substitutions);
		return;
	}
	Result.NegativeType = Context.Execute(ClassTypeQuery, ClassDefinition, true, Substitutions);
	Result.PositiveType = Context.Execute(ClassTypeQuery, ClassDefinition, false, Substitutions);
}

// The type of an argument of a call in type position, as a value has it: of a type identifier as
// GetTypeIdentifierValueType, of an integer literal the literal's own type. False if not handled, and of an error, whose
// type is the unknown type.
static bool GetCallArgumentType(IQueryContext& Context, const FTypeExpression& Argument, const VerseInc::CExpressionBase& Node, TQueryHandle<FType>& OutType)
{
	if (Argument.Kind == ETypeExpressionKind::IsType)
	{
		return Argument.NegativeType != Context.Execute(GlobalTypeQuery, ETypeKind::Unknown) && Node.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved
			&& GetTypeIdentifierValueType(Context, Argument, OutType);
	}
	if (Argument.Kind == ETypeExpressionKind::NotType && Node.GetNodeType() == VerseInc::EAstNodeType::Literal_Number)
	{
		const VerseInc::CExprNumber& Number = static_cast<const VerseInc::CExprNumber&>(Node);
		if (!Number._bIsFloat && !Number._bLegacyOctalUsed)
		{
			// As AnalyzeNumberLiteral
			const FIntBound Bound{true, static_cast<int64>(Number._Magnitude)};
			OutType = Context.Execute(IntTypeQuery, Bound, Bound);
			return true;
		}
	}

	// TODO: any other value: the expression analysis of an argument in type position
	return false;
}

// The type of the argument of Invocation, a call in type position, as a value has it: of one argument its type, else the
// tuple of them. False if not handled.
static bool GetCallArgumentType(IQueryContext& Context, const VerseInc::CExprInvocation& Invocation, const TArray<FTypeExpression>& Arguments, const TArray<const VerseInc::CExpressionBase*>& Nodes,
	TQueryHandle<FType>& OutType)
{
	FTypeList ElementTypes;
	for (int32 Index = 0; Index < Arguments.Num(); ++Index)
	{
		TQueryHandle<FType> ElementType;
		if (!GetCallArgumentType(Context, Arguments[Index], *Nodes[Index], ElementType))
		{
			return false;
		}
		ElementTypes.Types.Add(ElementType);
	}
	if (Invocation.GetArgument()->GetNodeType() != VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		OutType = ElementTypes.Types[0];
		return true;
	}
	const int32 NumElements = ElementTypes.Types.Num();
	OutType = Context.Execute(TupleTypeQuery, MoveTemp(ElementTypes), NumElements);
	return true;
}

// As ConstrainExpressionToType of the argument of a call to the parameter type of its function (LSA:16997-17001), for a
// function that is a parametric type whose argument is not a type for each parameter
static void ReportIncompatibleTypeArguments(IQueryContext& Context, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, const FFunctionSignature& Signature,
	const TArray<FTypeExpression>& Arguments, const TArray<const VerseInc::CExpressionBase*>& Nodes)
{
	// The type of each parameter of the instantiated function, which nothing has flowed into: `type`
	FTypeList ParamTypes;
	for (const FFunctionParam& Param : Signature.Params)
	{
		const FTypeType* Bound = Param.ImplicitParam.IsNullOrEmpty() ? nullptr : GetNormalType(Param.ImplicitParam.Get()->NegativeType).Get()->As<FTypeType>();
		if (Bound == nullptr || GetNormalType(Bound->NegativeType).Get()->Kind != ETypeKind::False || GetNormalType(Bound->PositiveType).Get()->Kind != ETypeKind::Any
			|| GetNormalType(Param.NegativeType).Get()->As<FTypeType>()->Constraints != Verse::ETypeConstraintFlags::None)
		{
			// TODO: a bound that is not `type`, and the constraints of the parameter's type (InstantiateTypeParameter)
			return;
		}
		ParamTypes.Types.Add(Context.Execute(TypeTypeQuery, Context.Execute(GlobalTypeQuery, ETypeKind::False), Context.Execute(GlobalTypeQuery, ETypeKind::Any), Verse::ETypeConstraintFlags::None));
	}
	TQueryHandle<FType> ParamsType;
	if (ParamTypes.Types.Num() == 1)
	{
		ParamsType = ParamTypes.Types[0];
	}
	else
	{
		const int32 NumParams = ParamTypes.Types.Num();
		ParamsType = Context.Execute(TupleTypeQuery, MoveTemp(ParamTypes), NumParams);
	}

	TQueryHandle<FType> ArgumentType;
	if (!GetCallArgumentType(Context, Invocation, Arguments, Nodes, ArgumentType) || IsCodeNotHandled(Context, ArgumentType))
	{
		return;
	}
	ReportGlitch(Scope, *Invocation.GetArgument(), VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
		uLang::CUTF8String("This function parameter expects a value of type %s, but this argument is an incompatible value of type %s.", AsCode(Context, *ParamsType.Get()).AsCString(),
			AsCode(Context, *ArgumentType.Get()).AsCString()));

	// TODO: the type the call has after the error, the function's with nothing flowed into its type variables
}

// As AnalyzeInvocation of the legacy compiler for a call, in type position, of a type (LSA:15860-15926): a call of the
// type, as a value's, which is no type
static void AnalyzeInvocationOfType(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, FTypeExpression& Result)
{
	if (Invocation._CallsiteBracketStyle == VerseInc::CExprInvocation::EBracketingStyle::SquareBrackets)
	{
		// TODO: a call that may fail (RequireEffects, LSA:15929-15950)
		return;
	}

	FTypeExpression CalleeType;
	AnalyzeTypeExpression(Context, Project, Scope, *Invocation.GetCallee(), CalleeType);
	if (CalleeType.Kind != ETypeExpressionKind::IsType || CalleeType.NegativeType == Context.Execute(GlobalTypeQuery, ETypeKind::Unknown) || IsCodeNotHandled(Context, CalleeType.NegativeType))
	{
		// TODO: a callee that is not handled or an error
		return;
	}

	// One argument, or a tuple of them
	TArray<const VerseInc::CExpressionBase*> ArgumentNodes;
	const VerseInc::CExpressionBase& Argument = *Invocation.GetArgument();
	if (Argument.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(Argument).GetSubExprs())
		{
			ArgumentNodes.Add(SubExpr.Get());
		}
	}
	else
	{
		ArgumentNodes.Add(&Argument);
	}
	TArray<FTypeExpression> ArgumentTypes;
	bool bArgumentIsTypes = ArgumentNodes.Num() > 0;
	for (const VerseInc::CExpressionBase* ArgumentNode : ArgumentNodes)
	{
		AnalyzeTypeExpression(Context, Project, Scope, *ArgumentNode, ArgumentTypes.AddDefaulted_GetRef());
		bArgumentIsTypes = bArgumentIsTypes && ArgumentTypes.Last().Kind == ETypeExpressionKind::IsType;
	}
	TQueryHandle<FType> ArgumentType;
	if (!GetCallArgumentType(Context, Invocation, ArgumentTypes, ArgumentNodes, ArgumentType))
	{
		return;
	}

	// Require that the argument is a subtype of the invoked type's domain
	FTypeRelationContext Relation{Context, Project, GetUploadedAtFNVersion(*Scope.Scope.Get()), Scope.Function};
	switch (Constrain(Relation, ArgumentType, CalleeType.NegativeType))
	{
	case ESubtype::Yes:
		break;
	case ESubtype::No:
	{
		// An argument that is a type or a tuple of types has the shape of a parametric type's argument list
		const FType& NegativeNormalType = *GetNormalType(CalleeType.NegativeType).Get();
		const FClassType* NegativeClass = NegativeNormalType.As<FClassType>();
		const FUnionType* NegativeUnion = NegativeNormalType.As<FUnionType>();
		const bool bIsNonParametricType = (NegativeClass != nullptr && NegativeClass->TypeVariableSubstitutions.IsEmpty()) || (NegativeUnion != nullptr && NegativeUnion->TypeVariableSubstitutions.IsEmpty());
		const uLang::CUTF8String NegativeTypeCode = AsCode(Context, *CalleeType.NegativeType.Get());
		if (bArgumentIsTypes && bIsNonParametricType)
		{
			ReportGlitch(Scope, Invocation, VerseLegacy::EDiagnostic::ErrSemantic_TypeArgumentsForNonParametricType,
				uLang::CUTF8String("%s is not a parametric type, so it cannot be given type arguments.", NegativeTypeCode.AsCString()));
		}
		else
		{
			if (IsCodeNotHandled(Context, ArgumentType))
			{
				return;
			}
			ReportGlitch(Scope, Invocation, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
				uLang::CUTF8String("This type predicate expects a value of type %s, but this argument is an incompatible value of type %s.", NegativeTypeCode.AsCString(),
					AsCode(Context, *ArgumentType.Get()).AsCString()));
		}
		break;
	}
	case ESubtype::NotHandled:
	default:
		return;
	}
	SetNotType(Result, "type invocation");
}

// As the constraints of CTypeAlias::GetTypeType (TypeAlias.h:82-93)
bool GetTypeAliasConstraints(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Alias, const TQueryHandle<FType>& NegativeType, const TQueryHandle<FType>& PositiveType,
	Verse::ETypeConstraintFlags& OutConstraints)
{
	OutConstraints = Verse::ETypeConstraintFlags::None;
	const TQueryHandle<FType> NormalPositiveType = GetNormalType(PositiveType);
	const ETypeKind AliasedTypeKind = NormalPositiveType.Get()->Kind;
	if (AliasedTypeKind == ETypeKind::Unknown)
	{
		// An aliased expression that is an error or no type: no value is of the unknown type, which so satisfies every
		// constraint (PositiveTypeConstraints, LST:5888-5895)
		OutConstraints = Verse::ETypeConstraintFlags::All;
		return true;
	}
	if (AliasedTypeKind == ETypeKind::Variable)
	{
		// TODO: an alias of a type variable, which satisfies what its bound states
		return false;
	}
	const FClassType* Class = NormalPositiveType.Get()->As<FClassType>();
	const FDefinition& AliasDeclaration = *Alias.Get();
	if (!IsSourceMember(AliasDeclaration))
	{
		// A built-in alias is of a type with no type in it or of a type former, whose type type is made with no constraints
		// (LSA:15157-15579). TODO: a built-in alias of a class
		return Class == nullptr;
	}
	if (Class != nullptr && (Class->Definition.Declaration.IsNullOrEmpty() || !IsSingleType(Context, GetNormalType(NegativeType), NormalPositiveType)))
	{
		// TODO: an alias of a built-in class, and an alias whose two types are not one class
		return false;
	}
	const FDeclaredType& Declared = *Context.Execute(DeclaredTypeQuery, Project, Alias).Get();
	const VerseInc::CExpressionBase* Aliased = GetAliasedExpression(Context, AliasDeclaration);
	if (Declared.Aliased.IsNullOrEmpty() || Aliased == nullptr)
	{
		return false;
	}

	// CTypeAlias::_Constraints: those of the type type of the aliased expression (MaybeFunctionTypes, LSA:23545-23551; InitType,
	// LSA:22761). Of the name of a class and of an instance of a parametric class they are TypeLiteralConstraints of the class
	// in the scope of this alias (LSA:13794-13799, 16839-16847), which the alias has below.
	const TQueryHandle<FDefinition>& AliasedDefinition = Declared.Aliased.Get()->Definition;
	const VerseInc::EAstNodeType AliasedNodeType = Aliased->GetNodeType();
	if (!AliasedDefinition.IsNullOrEmpty())
	{
		const FDefinition& AliasedDeclaration = *AliasedDefinition.Get();
		if (!IsSourceMember(AliasedDeclaration))
		{
			// A built-in alias, as above. TODO: any other built-in definition
			if (Class != nullptr || !IsBuiltIn(AliasedDeclaration) || AliasedDeclaration.BuiltIn.Get()->Kind != EDefinitionKind::TypeAlias)
			{
				return false;
			}
		}
		else
		{
			EDefinitionKind AliasedKind = EDefinitionKind::Data;
			if (!GetDefinitionKind(Context, AliasedDeclaration, AliasedKind))
			{
				return false;
			}
			switch (AliasedKind)
			{
			case EDefinitionKind::TypeAlias:
			{
				const FDeclaredType& AliasedDeclared = *Context.Execute(DeclaredTypeQuery, Project, AliasedDefinition).Get();
				if (AliasedDeclared.Kind != ETypeExpressionKind::IsType
					|| !GetTypeAliasConstraints(Context, Project, AliasedDefinition, AliasedDeclared.NegativeType, AliasedDeclared.PositiveType, OutConstraints))
				{
					return false;
				}
				break;
			}
			case EDefinitionKind::Class:
				if (Class == nullptr)
				{
					return false;
				}
				break;
			case EDefinitionKind::Enumeration:
			case EDefinitionKind::Union:
				// As CExprIdentifierEnum and CExprIdentifierUnion: the type type of the one type, with none
				break;
			case EDefinitionKind::Data:
			case EDefinitionKind::Enumerator:
			case EDefinitionKind::Function:
			case EDefinitionKind::Module:
			case EDefinitionKind::ModuleAlias:
			case EDefinitionKind::TypeVariable:
			case EDefinitionKind::UnionVariant:
			default:
				// TODO: the name of data whose type is a type type, which has the constraints of that type, as
				// `X:castable_subtype(any) = c`, `a := X`
				return false;
			}
		}
	}
	else if (AliasedNodeType == VerseInc::EAstNodeType::Invoke_Invocation)
	{
		// A type former makes its type type with no constraints (LSA:15157-15579). A call of a parametric type has those of
		// the function's return type, which has none, but where the one class of the result is the function's (LSA:16839-16847).
		FFunctionState ClassFunction;
		FTypeExpressionScope AliasScope;
		if (!GetMemberScope(Context, Project, AliasDeclaration.Scope, MakeAstNodeRef(AliasDeclaration.Node, *Aliased), ClassFunction, AliasScope))
		{
			return false;
		}
		const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Aliased);
		switch (GetTypeFormerCall(Context, Project, AliasScope, *Invocation.GetCallee()))
		{
		case ETypeFormerCall::Tuple:
		case ETypeFormerCall::Subtype:
		case ETypeFormerCall::CastableSubtype:
		case ETypeFormerCall::ConcreteSubtype:
		case ETypeFormerCall::CastableConcreteSubtype:
		case ETypeFormerCall::Generator:
			if (Class != nullptr)
			{
				return false;
			}
			break;
		case ETypeFormerCall::None:
		{
			const FParametricTypeCall Call = GetParametricTypeCall(Context, Project, AliasScope, Invocation);
			const FUnionType* Union = NormalPositiveType.Get()->As<FUnionType>();
			if (!Call.bParametricType || Call.bWrongArgumentCount
				|| (Class != nullptr ? !(Class->Definition.Declaration == Call.Function) : (Union == nullptr || !(Union->Definition.Declaration == Call.Function))))
			{
				// TODO: a call of a function that is no parametric type, and of one whose result is not its own class or
				// union: the constraints of the type type the function returns
				return false;
			}
			break;
		}
		case ETypeFormerCall::NotHandled:
		default:
			return false;
		}
	}
	else if (AliasedNodeType == VerseInc::EAstNodeType::MacroCall)
	{
		// `type{..}` makes its type type with no constraints (LSA:8232-8234)
		if (Class != nullptr || GetTypeMacroValue(Context, static_cast<const VerseInc::CExprMacroCall&>(*Aliased)) == nullptr)
		{
			return false;
		}
	}
	else if (Class != nullptr
		|| (AliasedNodeType != VerseInc::EAstNodeType::Invoke_ArrayFormer && AliasedNodeType != VerseInc::EAstNodeType::Invoke_MapFormer && AliasedNodeType != VerseInc::EAstNodeType::Invoke_OptionFormer
			&& AliasedNodeType != VerseInc::EAstNodeType::Invoke_Arrow))
	{
		// TODO: the type type of any other aliased expression (STypeTypes::_Constraints)
		return false;
	}
	if (Class == nullptr)
	{
		// No other type satisfies a constraint of its own (PositiveTypeConstraints, LST:5888-5927)
		return true;
	}

	// "Whether the class's constructor is accessible is decided where the alias is defined, not where it is used"
	Verse::ETypeConstraintFlags LiteralConstraints = Verse::ETypeConstraintFlags::None;
	if (!GetTypeLiteralConstraints(Context, Project, AliasDeclaration.Scope, GetUploadedAtFNVersion(*AliasDeclaration.Scope.Get()), Class->Definition.Declaration, LiteralConstraints))
	{
		return false;
	}
	OutConstraints |= LiteralConstraints;
	return true;
}

bool GetTypeArgumentConstraints(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const FTypeExpression& Argument,
	const VerseInc::CExpressionBase& Node, Verse::ETypeConstraintFlags& OutConstraints)
{
	OutConstraints = Verse::ETypeConstraintFlags::None;
	const VerseInc::EAstNodeType NodeType = Node.GetNodeType();
	if (NodeType == VerseInc::EAstNodeType::Invoke_ArrayFormer || NodeType == VerseInc::EAstNodeType::Invoke_MapFormer || NodeType == VerseInc::EAstNodeType::Invoke_OptionFormer
		|| NodeType == VerseInc::EAstNodeType::Invoke_Arrow)
	{
		return true;
	}
	if (NodeType == VerseInc::EAstNodeType::Invoke_Invocation)
	{
		const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(Node);
		switch (GetTypeFormerCall(Context, Project, Scope, *Invocation.GetCallee()))
		{
		case ETypeFormerCall::Tuple:
		case ETypeFormerCall::Subtype:
		case ETypeFormerCall::CastableSubtype:
		case ETypeFormerCall::ConcreteSubtype:
		case ETypeFormerCall::CastableConcreteSubtype:
		case ETypeFormerCall::Generator:
			return true;
		case ETypeFormerCall::None:
		{
			// A call of a parametric type has the constraints of the function's return type, which has none, but where the one
			// class of the result is the function's: those of the name of that class in the scope of the use (LSA:16837-16849).
			// A parametric class is not castable; the class of a function with no parameter is not parametric.
			const FParametricTypeCall Call = GetParametricTypeCall(Context, Project, Scope, Invocation);
			const TQueryHandle<FType> NormalPositiveType = GetNormalType(Argument.PositiveType);
			const FClassType* Class = NormalPositiveType.Get()->As<FClassType>();
			const FUnionType* Union = NormalPositiveType.Get()->As<FUnionType>();
			if (!Call.bParametricType || Call.bWrongArgumentCount)
			{
				// TODO: a call of a function that is no parametric type: the constraints of the type type the function returns
				return false;
			}
			if (Union != nullptr)
			{
				return Union->Definition.Declaration == Call.Function;
			}
			if (Class == nullptr || !(Class->Definition.Declaration == Call.Function) || !IsSingleType(Context, GetNormalType(Argument.NegativeType), NormalPositiveType))
			{
				// TODO: a call whose result is not the one class of the function
				return false;
			}
			if (!GetTypeLiteralConstraints(Context, Project, Scope.Scope, GetUploadedAtFNVersion(*Scope.Scope.Get()), Class->Definition.Declaration, OutConstraints))
			{
				return false;
			}
			const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Call.Function).Get();
			if (Signature.Kind != EFunctionSignatureKind::HasSignature)
			{
				return false;
			}
			if (Signature.Params.Num() > 0)
			{
				EnumRemoveFlags(OutConstraints, Verse::ETypeConstraintFlags::Castable);
			}
			return true;
		}
		case ETypeFormerCall::NotHandled:
		default:
			return false;
		}
	}
	if (NodeType == VerseInc::EAstNodeType::MacroCall)
	{
		// `type{..}` makes its type type with no constraints (LSA:8232-8234)
		return GetTypeMacroValue(Context, static_cast<const VerseInc::CExprMacroCall&>(Node)) != nullptr;
	}
	if (NodeType != VerseInc::EAstNodeType::Identifier_Unresolved || Argument.Definition.IsNullOrEmpty())
	{
		// TODO: any other expression that is a type
		return false;
	}

	const FDefinition& Definition = *Argument.Definition.Get();
	if (IsFunctionMember(Definition))
	{
		const FFunctionTypeVariable* TypeVariable = GetFunctionMemberState(Scope.Function, Argument.Definition).TypeVariable;
		if (TypeVariable == nullptr || !TypeVariable->NegativeType.Identity.IsZero() || TypeVariable->Variable.IsNullOrEmpty())
		{
			// TODO: a type variable whose bound is not known yet, where the bound is constrained and not the variable (the
			// Type case of MatchImpl)
			return false;
		}

		// As CExprIdentifierTypeVariable::GetResultType (LegacyExpression.cpp:372-378)
		const FTypeVariableType& Variable = *TypeVariable->Variable.Get();
		OutConstraints = Variable.ExplicitParamVariable.IsNullOrEmpty() ? Verse::ETypeConstraintFlags::None : PositiveTypeConstraints(Variable);
		return true;
	}

	if (!IsSourceMember(Definition))
	{
		// A built-in type alias has none. TODO: `false`, `true` and `void`, which the legacy compiler analyzes as the values
		// they also are, and any other built-in definition
		const ETypeKind AliasedKind = GetNormalType(Argument.PositiveType).Get()->Kind;
		return IsBuiltIn(Definition) && Definition.BuiltIn.Get()->Kind == EDefinitionKind::TypeAlias && AliasedKind != ETypeKind::False && AliasedKind != ETypeKind::True
			&& AliasedKind != ETypeKind::Void && GetTypeAliasConstraints(Context, Project, Argument.Definition, Argument.NegativeType, Argument.PositiveType, OutConstraints);
	}
	EDefinitionKind Kind = EDefinitionKind::Class;
	if (!GetDefinitionKind(Context, Definition, Kind))
	{
		return false;
	}
	switch (Kind)
	{
	case EDefinitionKind::Class:
	{
		// As the Class case of ResolveIdentifierToDefinition, with GetTypeType of the class in the scope of the use
		const FClassType* Class = GetNormalType(Argument.PositiveType).Get()->As<FClassType>();
		return Class != nullptr && Class->TypeVariableSubstitutions.IsEmpty() && Class->Definition.Declaration == Argument.Definition
			&& Context.Execute(ClassSpecifiersQuery, Project, Argument.Definition).Get()->bClass
			&& GetTypeLiteralConstraints(Context, Project, Scope.Scope, GetUploadedAtFNVersion(*Scope.Scope.Get()), Argument.Definition, OutConstraints);
	}
	case EDefinitionKind::Enumeration:
	case EDefinitionKind::Union:
		return true;
	case EDefinitionKind::TypeAlias:
	{
		// As the TypeAlias case, with CTypeAlias::GetTypeType
		const FDeclaredType& Declared = *Context.Execute(DeclaredTypeQuery, Project, Argument.Definition).Get();
		return Declared.Kind == ETypeExpressionKind::IsType && GetTypeAliasConstraints(Context, Project, Argument.Definition, Declared.NegativeType, Declared.PositiveType, OutConstraints);
	}
	case EDefinitionKind::Data:
	case EDefinitionKind::Enumerator:
	case EDefinitionKind::Function:
	case EDefinitionKind::Module:
	case EDefinitionKind::ModuleAlias:
	case EDefinitionKind::TypeVariable:
	case EDefinitionKind::UnionVariant:
	default:
		// TODO: data that is a type
		return false;
	}
}

// Whether Argument is a type variable of a `where` whose type is not within what a parameter written before it required,
// which AnalyzeImplicitParam reported: the legacy compiler reports no use of the variable after that
static bool IsOutsideRequiredType(FTypeRelationContext& Relation, FFunctionState* Function, const FTypeExpression& Argument)
{
	if (Argument.NegativeType != Argument.PositiveType)
	{
		return false;
	}
	for (; Function != nullptr; Function = Function->Enclosing)
	{
		for (const FFunctionTypeVariable& TypeVariable : Function->TypeVariables)
		{
			if (TQueryHandle<FType>(TypeVariable.Variable) == Argument.PositiveType && !TypeVariable.RequiredType.Identity.IsZero())
			{
				const FTypeType* RequiredType = GetNormalType(TypeVariable.RequiredType).Get()->As<FTypeType>();
				const FTypeType* VariableType = GetNormalType(TypeVariable.Variable.Get()->NegativeType).Get()->As<FTypeType>();
				return RequiredType != nullptr && VariableType != nullptr && Constrain(Relation, VariableType->PositiveType, RequiredType->PositiveType) == ESubtype::No;
			}
		}
	}
	return false;
}

// Whether Node, an argument of a call of a parametric type, is a call of a function in the ring of whose body the expression
// is (GetBodyRingFunction). Where the legacy compiler came to that function first the call is of the function as written:
// what the parameter requires flows into the function's return type, and the type of the function's body, which is never
// concrete, is held against it where the function is validated (ValidateFunctionBody, LSA:9763-9767).
static bool IsBodyRingCall(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node)
{
	if (Node.GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
	{
		return false;
	}
	const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(Node);
	if (GetTypeFormerCall(Context, Project, Scope, *Invocation.GetCallee()) != ETypeFormerCall::None)
	{
		return false;
	}
	const FParametricTypeCall Call = GetParametricTypeCall(Context, Project, Scope, Invocation);
	return Call.bParametricType && !GetBodyRingFunction(Context, Project, Scope, Call.Function).IsNullOrEmpty();
}

// As ConstrainExpressionToType of the argument of a call of a parametric type to the type of its parameters (LSA:16997-17001),
// where each argument is a type, for what InstantiateTypeParameter does not read: whether the argument is within the bound
// of its parameter, and has the constraints the parameter's type has (the Type case of MatchImpl). Reports the first that is
// not. Made where the names are checked: it reads the super types and what a class is castable and concrete by, which no
// type waits for. What a parameter requires of a type variable of a `where` is kept wherever. False if not handled.
static bool RequireTypeArgumentsInBounds(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation,
	TConstArrayView<FFunctionParam> Params, const TArray<FTypeExpression>& Arguments, const TArray<const VerseInc::CExpressionBase*>& Nodes)
{
	const uint32 UploadedAtFNVersion = GetUploadedAtFNVersion(*Scope.Scope.Get());
	const TQueryHandle<FType> UnknownType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
	bool bInBounds = true;
	for (int32 ParamIndex = 0; ParamIndex < Params.Num() && bInBounds; ++ParamIndex)
	{
		const FFunctionParam& Param = Params[ParamIndex];
		const FTypeExpression& Argument = Arguments[ParamIndex];
		const FTypeType& Bound = *GetNormalType(Param.ImplicitParam.Get()->NegativeType).Get()->As<FTypeType>();
		const Verse::ETypeConstraintFlags Required = GetNormalType(Param.NegativeType).Get()->As<FTypeType>()->Constraints;
		const bool bBoundIsType = GetNormalType(Bound.PositiveType).Get()->Kind == ETypeKind::Any;
		if (Argument.NegativeType == UnknownType || (bBoundIsType && Required == Verse::ETypeConstraintFlags::None))
		{
			// An argument that is an error is constrained to anything (the CUnknownType case of MatchImpl)
			continue;
		}
		if (FFunctionTypeVariable* UnknownBound = Argument.NegativeType == Argument.PositiveType ? FindUnknownBound(Scope.Function, Argument.PositiveType) : nullptr)
		{
			// A type variable of a `where` whose type is not analyzed yet: the type of the parameter flows into its negative
			// bound (the Type case of MatchImpl), which AnalyzeImplicitParam holds the variable's type against. The bound is
			// of an instance of the function type by then, which has no alias (Substitute).
			const TQueryHandle<FType> ParamType = Context.Execute(TypeTypeQuery, GetNormalType(Bound.NegativeType), GetNormalType(Bound.PositiveType), Required);
			if (Scope.UseChecks == nullptr)
			{
				// The meet may read the super types of a class, which no type waits for: the first is kept
				if (UnknownBound->RequiredType.Identity.IsZero())
				{
					UnknownBound->RequiredType = ParamType;
				}
				continue;
			}
			FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
			const TQueryHandle<FType> RequiredType = UnknownBound->RequiredType.Identity.IsZero() ? ParamType : Meet(Relation, UnknownBound->RequiredType, ParamType);
			if (RequiredType.Identity.IsZero())
			{
				// TODO: what Meet does not handle
				return false;
			}
			UnknownBound->RequiredType = RequiredType;
			continue;
		}
		if (Scope.UseChecks == nullptr)
		{
			// The checks are made where the names are checked
			continue;
		}
		if (!bBoundIsType)
		{
			FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, Scope.Function};
			switch (Constrain(Relation, Argument.PositiveType, Bound.PositiveType))
			{
			case ESubtype::Yes:
				break;
			case ESubtype::No:
				if (IsOutsideRequiredType(Relation, Scope.Function, Argument))
				{
					break;
				}
				if (IsBodyRingCall(Context, Project, Scope, *Nodes[ParamIndex]))
				{
					// TODO: ErrSemantic_IncompatibleReturnValue at the function, where it is the one of its ring that the legacy
					// compiler came to first; ErrSemantic_IncompatibleArgument here where it is another
					return false;
				}
				bInBounds = false;
				continue;
			case ESubtype::NotHandled:
			default:
				return false;
			}
		}
		if (Required != Verse::ETypeConstraintFlags::None && VerseLegacy::VerseFN::UploadedAtFNVersion::EnforceCastableAndConcreteSubtype(UploadedAtFNVersion))
		{
			// As MatchTypeConstraintFlags
			Verse::ETypeConstraintFlags Constraints = Verse::ETypeConstraintFlags::None;
			if (!GetTypeArgumentConstraints(Context, Project, Scope, Argument, *Nodes[ParamIndex], Constraints))
			{
				return false;
			}
			if (IsBodyRingCall(Context, Project, Scope, *Nodes[ParamIndex]))
			{
				EnumRemoveFlags(Constraints, Verse::ETypeConstraintFlags::Concrete);
				if (!EnumHasAllFlags(Constraints, Required))
				{
					// TODO: as of a call that is not within the bound, above
					return false;
				}
			}
			bInBounds = EnumHasAllFlags(Constraints, Required);
		}
	}
	if (bInBounds)
	{
		return true;
	}

	// The type of the parameters as the instantiated function has it, where the flow types of each variable have its bound, and
	// the type the arguments have as values
	FTypeList ParamTypes;
	FTypeList ArgumentTypes;
	for (int32 ParamIndex = 0; ParamIndex < Params.Num(); ++ParamIndex)
	{
		const FFunctionParam& Param = Params[ParamIndex];
		const FTypeExpression& Argument = Arguments[ParamIndex];
		const FTypeType& Bound = *GetNormalType(Param.ImplicitParam.Get()->NegativeType).Get()->As<FTypeType>();
		ParamTypes.Types.Add(Context.Execute(TypeTypeQuery, Bound.NegativeType, Bound.PositiveType, GetNormalType(Param.NegativeType).Get()->As<FTypeType>()->Constraints));

		Verse::ETypeConstraintFlags Constraints = Verse::ETypeConstraintFlags::None;
		if (Argument.NegativeType == UnknownType || !GetTypeArgumentConstraints(Context, Project, Scope, Argument, *Nodes[ParamIndex], Constraints))
		{
			// TODO: the code of the type of an argument that is an error, and of one whose constraints are not handled
			return false;
		}
		ArgumentTypes.Types.Add(Context.Execute(TypeTypeQuery, Argument.NegativeType, Argument.PositiveType, Constraints));
	}
	TQueryHandle<FType> ParamsType = ParamTypes.Types[0];
	TQueryHandle<FType> ArgumentType = ArgumentTypes.Types[0];
	if (Invocation.GetArgument()->GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		const int32 NumParams = ParamTypes.Types.Num();
		ParamsType = Context.Execute(TupleTypeQuery, MoveTemp(ParamTypes), NumParams);
		ArgumentType = Context.Execute(TupleTypeQuery, MoveTemp(ArgumentTypes), NumParams);
	}
	if (IsCodeNotHandled(Context, ParamsType) || IsCodeNotHandled(Context, ArgumentType))
	{
		return false;
	}
	const VerseInc::CExpressionBase& ArgumentNode = *Invocation.GetArgument();
	if (Scope.UseChecks->Glitches != nullptr && !ArgumentNode.GetMappedVstNode().Member.IsNullOrEmpty())
	{
		ReportGlitch(*Scope.UseChecks->Glitches, ArgumentNode, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
			uLang::CUTF8String("This function parameter expects a value of type %s, but this argument is an incompatible value of type %s.", AsCode(Context, *ParamsType.Get()).AsCString(),
				AsCode(Context, *ArgumentType.Get()).AsCString()));
	}
	return true;
}

// As ConstrainExpressionToType of the argument of a call of a parametric type (LSA:16997-17001) where the function is not
// instantiated (GetBodyRingFunction): each argument is held against the type of its parameter as written, which the type variable
// of that parameter alone is a value of. Reports the arguments where one is another type.
static ESubtype RequireOwnTypeVariables(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation,
	TConstArrayView<FFunctionParam> Params, const TArray<FTypeExpression>& Arguments, const TArray<const VerseInc::CExpressionBase*>& Nodes)
{
	const TQueryHandle<FType> UnknownType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
	bool bHasUnknownBound = false;
	for (const FFunctionState* State = Scope.Function; State != nullptr; State = State->Enclosing)
	{
		bHasUnknownBound = bHasUnknownBound || State->TypeVariables.ContainsByPredicate([](const FFunctionTypeVariable& TypeVariable) { return !TypeVariable.NegativeType.Identity.IsZero(); });
	}
	bool bOwn = true;
	for (int32 ParamIndex = 0; ParamIndex < Params.Num(); ++ParamIndex)
	{
		const FFunctionParam& Param = Params[ParamIndex];
		const FTypeExpression& Argument = Arguments[ParamIndex];
		if (Param.ImplicitParam.IsNullOrEmpty())
		{
			return ESubtype::NotHandled;
		}
		if (Argument.NegativeType == UnknownType)
		{
			// An argument that is an error is constrained to anything (the CUnknownType case of MatchImpl)
			continue;
		}
		const TQueryHandle<FType> Own(Param.ImplicitParam);
		if (Argument.NegativeType == Own && Argument.PositiveType == Own)
		{
			continue;
		}
		const auto IsOfUnknownBound = [&Scope, bHasUnknownBound](const TQueryHandle<FType>& Type)
		{
			return bHasUnknownBound
				&& (FindUnknownBound(Scope.Function, Type) != nullptr || (GetNormalType(Type).Get()->Kind != ETypeKind::Variable && MayHaveTypeVariable(Scope.Function, Type)));
		};
		if (IsOfUnknownBound(Argument.NegativeType) || IsOfUnknownBound(Argument.PositiveType))
		{
			// TODO: a type variable of a `where` whose type is not analyzed yet, or a type that may be made of one: the type of
			// the parameter as written flows into its bound, which AnalyzeImplicitParam holds the variable's type against
			return ESubtype::NotHandled;
		}
		const TQueryHandle<FType> Negative = GetNormalType(Argument.NegativeType);
		const TQueryHandle<FType> Positive = GetNormalType(Argument.PositiveType);
		if (Negative == Own && Positive == Own)
		{
			continue;
		}
		if (Negative != Positive)
		{
			// The two types of one class, an instance of a parametric class among them, are another type
			const FClassType* NegativeClass = Negative.Get()->As<FClassType>();
			const FClassType* PositiveClass = Positive.Get()->As<FClassType>();
			if (NegativeClass == nullptr || PositiveClass == nullptr || NegativeClass->Definition.Declaration != PositiveClass->Definition.Declaration)
			{
				// TODO: any other argument of two types
				return ESubtype::NotHandled;
			}
		}
		if (const FTypeVariableType* Other = Positive.Get()->As<FTypeVariableType>())
		{
			const FTypeType* Bound = GetNormalType(Other->NegativeType).Get()->As<FTypeType>();
			if (Bound == nullptr || GetNormalType(Bound->NegativeType).Get()->Kind != ETypeKind::False)
			{
				// TODO: a type variable with a lower bound, which may be over the parameter's
				return ESubtype::NotHandled;
			}
		}
		bOwn = false;
	}
	if (bOwn)
	{
		return ESubtype::Yes;
	}
	if (Scope.UseChecks == nullptr || Scope.UseChecks->Glitches == nullptr)
	{
		return ESubtype::No;
	}

	// The type of the parameters as written, and the type the arguments have as values
	FTypeList ParamTypes;
	FTypeList ArgumentTypes;
	for (int32 ParamIndex = 0; ParamIndex < Params.Num(); ++ParamIndex)
	{
		const FTypeExpression& Argument = Arguments[ParamIndex];
		ParamTypes.Types.Add(Params[ParamIndex].NegativeType);

		Verse::ETypeConstraintFlags Constraints = Verse::ETypeConstraintFlags::None;
		if (Argument.NegativeType == UnknownType || !GetTypeArgumentConstraints(Context, Project, Scope, Argument, *Nodes[ParamIndex], Constraints))
		{
			// TODO: the code of the type of an argument that is an error, and of one whose constraints are not handled
			return ESubtype::NotHandled;
		}
		ArgumentTypes.Types.Add(Context.Execute(TypeTypeQuery, Argument.NegativeType, Argument.PositiveType, Constraints));
	}
	TQueryHandle<FType> ParamsType = ParamTypes.Types[0];
	TQueryHandle<FType> ArgumentType = ArgumentTypes.Types[0];
	if (Invocation.GetArgument()->GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		const int32 NumParams = ParamTypes.Types.Num();
		ParamsType = Context.Execute(TupleTypeQuery, MoveTemp(ParamTypes), NumParams);
		ArgumentType = Context.Execute(TupleTypeQuery, MoveTemp(ArgumentTypes), NumParams);
	}
	const VerseInc::CExpressionBase& ArgumentNode = *Invocation.GetArgument();
	if (IsCodeNotHandled(Context, ParamsType) || IsCodeNotHandled(Context, ArgumentType) || ArgumentNode.GetMappedVstNode().Member.IsNullOrEmpty())
	{
		return ESubtype::NotHandled;
	}
	ReportGlitch(*Scope.UseChecks->Glitches, ArgumentNode, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
		uLang::CUTF8String("This function parameter expects a value of type %s, but this argument is an incompatible value of type %s.", AsCode(Context, *ParamsType.Get()).AsCString(),
			AsCode(Context, *ArgumentType.Get()).AsCString()));
	return ESubtype::No;
}

// As AnalyzeInvocation of the legacy compiler for a call, in type position, of Call.Function, a built-in function of explicit
// type parameters that returns a type (IsBuiltInTypeFunction): `weak_map(k, v)`. The type is the one the function's return
// type has, with what Instantiate and the arguments leave for its type variables.
static void AnalyzeBuiltInTypeFunctionCall(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation,
	const FParametricTypeCall& Call, FTypeExpression& Result)
{
	// The callee is a use of the function, as any identifier
	check(Invocation.GetCallee()->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved);
	if (!RequireUsableIdentifier(Scope, static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Invocation.GetCallee()), Call.Function))
	{
		return;
	}
	if (Call.bWrongArgumentCount)
	{
		// TODO: ErrSemantic_IncompatibleArgument of arguments that are not one for each parameter (ConstrainExpressionToType,
		// LSA:16998-17002)
		return;
	}

	const FBuiltInSignature& Signature = Call.Function.Get()->BuiltIn.Get()->Signature;
	TArray<FFunctionParam> Params;
	TArray<FTypeExpression> ArgumentTypes;
	for (int32 ParamIndex = 0; ParamIndex < Signature.Params.Num(); ++ParamIndex)
	{
		AnalyzeTypeExpression(Context, Project, Scope, *Call.Arguments[ParamIndex], ArgumentTypes.AddDefaulted_GetRef());
		if (ArgumentTypes.Last().Kind != ETypeExpressionKind::IsType)
		{
			// TODO: not handled, or not a type: ErrSemantic_IncompatibleArgument
			return;
		}
		if (!RequireNoAttributeClassArgument(Scope, ArgumentTypes.Last(), *Call.Arguments[ParamIndex]))
		{
			// TODO: a class whose super classes are not handled
			return;
		}
		const FBuiltInDefinition& BuiltInParam = *Signature.Params[ParamIndex].Get();
		FFunctionParam& Param = Params.AddDefaulted_GetRef();
		Param.Name = BuiltInParam.Name;
		Param.NegativeType = BuiltInParam.NegativeType;
		Param.PositiveType = BuiltInParam.NegativeType;
		Param.ImplicitParam = BuiltInParam.ImplicitParam;
	}

	// The key is held against its bound, `subtype(comparable)`, where the names are checked. The meet of a bound that is not
	// `type` with an argument the bound is a subtype of is the bound: `comparable` as the key.
	FTypeRelationContext BoundRelation{Context, Project, GetUploadedAtFNVersion(*Scope.Scope.Get()), Scope.Function};
	FTypeVariableSubstitutionList Substitutions;
	for (int32 ParamIndex = 0; ParamIndex < Params.Num(); ++ParamIndex)
	{
		FTypeExpression Argument = ArgumentTypes[ParamIndex];
		const FTypeType* Bound = GetNormalType(Params[ParamIndex].ImplicitParam.Get()->NegativeType).Get()->As<FTypeType>();
		if (Bound != nullptr && GetNormalType(Bound->PositiveType).Get()->Kind != ETypeKind::Any && Constrain(BoundRelation, Bound->PositiveType, Argument.NegativeType) == ESubtype::Yes)
		{
			Argument.NegativeType = GetNormalType(Bound->PositiveType);
		}
		if (!InstantiateTypeParameter(Context, Project, Scope, Params[ParamIndex], Argument, Substitutions))
		{
			return;
		}
	}
	if (!RequireTypeArgumentsInBounds(Context, Project, Scope, Invocation, Params, ArgumentTypes, Call.Arguments))
	{
		return;
	}

	// The type type the function returns, with these for its type variables
	const FTypeType& ReturnType = *GetNormalType(Signature.FunctionType.Get()->ReturnType).Get()->As<FTypeType>();
	FTypeRelationContext Relation{Context, Project, GetUploadedAtFNVersion(*Scope.Scope.Get()), Scope.Function};
	const TQueryHandle<FType> NegativeType = Substitute(Relation, ReturnType.NegativeType, ETypePolarity::Negative, Substitutions.Substitutions);
	const TQueryHandle<FType> PositiveType = Substitute(Relation, ReturnType.PositiveType, ETypePolarity::Positive, Substitutions.Substitutions);
	if (NegativeType.IsNullOrEmpty() || PositiveType.IsNullOrEmpty())
	{
		// TODO: what Substitute does not handle
		return;
	}
	Result.Kind = ETypeExpressionKind::IsType;
	Result.NegativeType = NegativeType;
	Result.PositiveType = PositiveType;
}

// As AnalyzeInvocation of the legacy compiler for a call, in type position, of a function that is a parametric type: `c(int)`
static void AnalyzeParametricTypeInstance(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, FTypeExpression& Result)
{
	const FParametricTypeCall Call = GetParametricTypeCall(Context, Project, Scope, Invocation);
	for (const TQueryHandle<FDefinition>& InProgress : Call.OverloadsInProgress)
	{
		// As Instantiate with no function type (LSA:23816-23826), of each function of the name ResolveOverloads comes to
		if (!ReportSignatureDependsOnItself(Scope, *InProgress.Get()))
		{
			return;
		}
	}
	if (Call.bDependsOnItself)
	{
		// As Instantiate with no function type (LSA:23816-23826): the callee is an error
		if (ReportSignatureDependsOnItself(Scope, *Call.Function.Get()))
		{
			SetUnknownType(Context, Result);
		}
		return;
	}
	if (Call.bMadeOfItself)
	{
		// As Instantiate of a function with no return type that is used outside its own definition (LSA:23857-23873): the
		// function is of the unknown types, and so is what the call returns
		if (ReportTypeMadeOfItself(Scope, *Call.Function.Get()))
		{
			SetUnknownType(Context, Result);
		}
		return;
	}
	if (Call.bType)
	{
		// What this reports of a call it does not handle is dropped where the call is a value, which is analyzed as one
		FGlitchList CallGlitches;
		FTypeExpressionScope CallScope = Scope;
		CallScope.Glitches = Scope.Glitches != nullptr ? &CallGlitches : nullptr;
		AnalyzeInvocationOfType(Context, Project, CallScope, Invocation, Result);
		if (Scope.Glitches != nullptr && (Result.Kind != ETypeExpressionKind::NotHandled || !IsValueInTypePosition(Context, Scope, Invocation)))
		{
			Append(*Scope.Glitches, CallGlitches);
		}
		return;
	}
	if (Call.bBuiltInTypeFunction)
	{
		AnalyzeBuiltInTypeFunctionCall(Context, Project, Scope, Invocation, Call, Result);
		return;
	}
	if (Call.bFunction)
	{
		AnalyzeFunctionCallInTypePosition(Context, Project, Scope, Invocation, Call.Function, Result);
		return;
	}
	if (Call.bData)
	{
		AnalyzeDataCallInTypePosition(Context, Project, Scope, Invocation, Call.Function, Result);
		return;
	}
	if (!Call.bParametricType && !Call.bWrongArgumentCount)
	{
		return;
	}

	// The callee is a use of the function, as any identifier
	check(Invocation.GetCallee()->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved);
	if (!RequireUsableIdentifier(Scope, static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Invocation.GetCallee()), Call.Function))
	{
		return;
	}
	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Call.Function).Get();
	const TQueryHandle<FDefinition> RingFunction = GetBodyRingFunction(Context, Project, Scope, Call.Function);
	const bool bInBodyRing = !RingFunction.IsNullOrEmpty();
	if (Call.bWrongArgumentCount)
	{
		if (bInBodyRing)
		{
			// TODO: ErrSemantic_IncompatibleArgument by the type of the parameters as written (LSA:16997-17001)
			return;
		}
		AnalyzeWrongTypeArgumentCount(Context, Project, Scope, Invocation, Call, Signature, Result);
		return;
	}

	TArray<FTypeExpression> ArgumentTypes;
	bool bArgumentsAreTypes = Call.bParametricType;
	bool bArgumentsHandled = true;
	for (const VerseInc::CExpressionBase* Argument : Call.Arguments)
	{
		AnalyzeTypeExpression(Context, Project, Scope, *Argument, ArgumentTypes.AddDefaulted_GetRef());
		bArgumentsAreTypes = bArgumentsAreTypes && ArgumentTypes.Last().Kind == ETypeExpressionKind::IsType;
		bArgumentsHandled = RequireNoAttributeClassArgument(Scope, ArgumentTypes.Last(), *Argument) && bArgumentsHandled;
	}
	if (!bArgumentsHandled)
	{
		// TODO: a class whose super classes are not handled
		return;
	}
	if (!bArgumentsAreTypes)
	{
		if (!bInBodyRing)
		{
			ReportIncompatibleTypeArguments(Context, Scope, Invocation, Signature, ArgumentTypes, Call.Arguments);
		}
		return;
	}
	if (bInBodyRing)
	{
		if (RingFunction != Call.Function && Signature.Params.Num() > 0
			&& !Context.Execute(TypeDependenciesQuery, Project, RingFunction).Get()->BodiesOfValueRing.Contains(Call.Function))
		{
			// TODO: a ring that the signature of a method closes. A use in one has the method as its function, so the
			// functions are not of one component (Instantiate): the function the legacy compiler comes to first is called
			// as written, the others are instantiated. Of a function with no parameter the two are one type.
			return;
		}

		// As Instantiate of a function that is not Generalized (LSA:23853-23856): the call is of the function as written
		const FTypeType* ReturnType = GetNormalType(Signature.PositiveType.Get()->ReturnType).Get()->As<FTypeType>();
		const ESubtype Own = RequireOwnTypeVariables(Context, Project, Scope, Invocation, Signature.Params, ArgumentTypes, Call.Arguments);
		const FTypeDependencies& RingDependencies = *Context.Execute(TypeDependenciesQuery, Project, RingFunction).Get();
		if (Scope.bSuperType && IsSuperTypeItself(Context, RingFunction, Invocation) && RingFunction != Call.Function && RingDependencies.bBasesOfRingOpen)
		{
			// TODO: a ring of super types with a call of a name that means several functions, where which of them the call
			// is of is not known by the count of its arguments
			return;
		}
		if (Scope.bSuperType && IsSuperTypeItself(Context, RingFunction, Invocation) && (RingFunction == Call.Function || RingDependencies.BasesOfRing.Contains(Call.Function)))
		{
			if (Own == ESubtype::NotHandled)
			{
				return;
			}

			// The class would be a super type of its own, as a call of its function or through the classes of other
			// functions: the call is no class, in each class of the ring. The legacy compiler reports the one of them whose
			// super type it analyzes while the class of the function called is not made yet. A call of a function of the
			// ring that makes no ring of super types is the class as the function is written, here and as an argument.
			Result.Kind = ETypeExpressionKind::IsType;
			Result.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Any);
			Result.PositiveType = Context.Execute(GlobalTypeQuery, ETypeKind::False);
			return;
		}
		if (ReturnType == nullptr || Own == ESubtype::NotHandled || (Own != ESubtype::Yes && !(Scope.bSuperType && RingFunction != Call.Function)))
		{
			// TODO: the type of a call with an argument that is no value of its parameter, which is what the function returns
			// as written all the same: here of a call in the super types of the other function of the ring alone
			return;
		}
		Result.Kind = ETypeExpressionKind::IsType;
		Result.NegativeType = ReturnType->NegativeType;
		Result.PositiveType = ReturnType->PositiveType;
		return;
	}

	FTypeVariableSubstitutionList Substitutions;
	for (int32 ParamIndex = 0; ParamIndex < Signature.Params.Num(); ++ParamIndex)
	{
		if (!InstantiateTypeParameter(Context, Project, Scope, Signature.Params[ParamIndex], ArgumentTypes[ParamIndex], Substitutions))
		{
			return;
		}
	}
	if (!RequireTypeArgumentsInBounds(Context, Project, Scope, Invocation, Signature.Params, ArgumentTypes, Call.Arguments))
	{
		return;
	}

	if (!Signature.bParametricTypeScope)
	{
		// The type the function's body denotes, with these for its type variables
		const FTypeType* ReturnType = GetNormalType(Signature.PositiveType.Get()->ReturnType).Get()->As<FTypeType>();
		check(ReturnType != nullptr);
		FTypeRelationContext Relation{Context, Project, GetUploadedAtFNVersion(*Scope.Scope.Get()), Scope.Function};
		const bool bInstantiated = Substitutions.Substitutions.Num() > 0;
		const TQueryHandle<FType> NegativeType = bInstantiated ? Substitute(Relation, ReturnType->NegativeType, ETypePolarity::Negative, Substitutions.Substitutions) : ReturnType->NegativeType;
		const TQueryHandle<FType> PositiveType = bInstantiated ? Substitute(Relation, ReturnType->PositiveType, ETypePolarity::Positive, Substitutions.Substitutions) : ReturnType->PositiveType;
		// Null is what Substitute answers where it is not handled. The type may be a type variable of the running
		// signature, which that signature makes and nothing reads before it has its bounds.
		if (NegativeType.Identity.IsZero() || PositiveType.Identity.IsZero())
		{
			// TODO: a substitution that is not handled (TypeRelations.h)
			return;
		}
		Result.Kind = ETypeExpressionKind::IsType;
		Result.NegativeType = NegativeType;
		Result.PositiveType = PositiveType;
		return;
	}

	// The type type the function returns, of its class or union with these for its type variables
	FTypeDefinition ClassDefinition;
	ClassDefinition.Declaration = Call.Function;
	ClassDefinition.ClassName = GetFunctionBodyMacroName(Call.Function.Get()->Name, Signature.Params);
	Result.Kind = ETypeExpressionKind::IsType;
	if (GetUnionMacroCall(Context, *Call.Function.Get()) != nullptr)
	{
		Result.NegativeType = Context.Execute(UnionTypeQuery, ClassDefinition, true, Substitutions);
		Result.PositiveType = Context.Execute(UnionTypeQuery, ClassDefinition, false, Substitutions);
		return;
	}
	Result.NegativeType = Context.Execute(ClassTypeQuery, ClassDefinition, true, Substitutions);
	Result.PositiveType = Context.Execute(ClassTypeQuery, ClassDefinition, false, Substitutions);
}

ETypeFormerCall GetTypeFormerCall(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Callee)
{
	const FTypeFormerWords* Words = Context.GetQueryData<FTypeFormerWords>();
	if (VerseInc::IsPlainIdentifier(Callee, Context.GetQueryData<FTypeExpressionWords>()->TupleCall))
	{
		return ETypeFormerCall::Tuple;
	}
	if (VerseInc::IsPlainIdentifier(Callee, Words->SubtypeCall))
	{
		return ETypeFormerCall::Subtype;
	}
	if (VerseInc::IsPlainIdentifier(Callee, Words->CastableSubtypeCall))
	{
		return GetBuiltInCall(Context, Scope, Words->CastableSubtypeCall, ETypeFormerCall::CastableSubtype);
	}
	if (VerseInc::IsPlainIdentifier(Callee, Words->ConcreteSubtypeCall))
	{
		return GetBuiltInCall(Context, Scope, Words->ConcreteSubtypeCall, ETypeFormerCall::ConcreteSubtype);
	}
	if (VerseInc::IsPlainIdentifier(Callee, Words->CastableConcreteSubtypeCall))
	{
		return GetBuiltInCall(Context, Scope, Words->CastableConcreteSubtypeCall, ETypeFormerCall::CastableConcreteSubtype);
	}
	if (VerseInc::IsPlainIdentifier(Callee, Words->GeneratorCall))
	{
		return ETypeFormerCall::Generator;
	}
	return ETypeFormerCall::None;
}

// As the type formers of AnalyzeInvocation of the legacy compiler
static void AnalyzeTypeInvocation(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprInvocation& Invocation, FTypeExpression& Result)
{
	const VerseInc::CExpressionBase* Callee = Invocation.GetCallee().Get();
	if (Callee == nullptr)
	{
		return;
	}

	// The word of a built-in macro that is called
	AnalyzeMacroWordCallInTypePosition(Context, Scope, Invocation, Result);
	if (Result.Kind != ETypeExpressionKind::NotHandled)
	{
		return;
	}

	const ETypeFormerCall TypeFormer = GetTypeFormerCall(Context, Project, Scope, *Callee);
	switch (TypeFormer)
	{
	case ETypeFormerCall::Tuple:
		AnalyzeTupleType(Context, Project, Scope, Invocation, Result);
		break;
	case ETypeFormerCall::Subtype:
	case ETypeFormerCall::CastableSubtype:
	case ETypeFormerCall::ConcreteSubtype:
	case ETypeFormerCall::CastableConcreteSubtype:
		AnalyzeSubtype(Context, Project, Scope, Invocation, TypeFormer, Result);
		break;
	case ETypeFormerCall::Generator:
		AnalyzeGeneratorTypeFormer(Context, Project, Scope, Invocation, Result);
		break;
	case ETypeFormerCall::None:
		AnalyzeParametricTypeInstance(Context, Project, Scope, Invocation, Result);
		break;
	case ETypeFormerCall::NotHandled:
		// TODO: a word of the castable family where no name is looked up (LookupName): the predicate, or a call of a
		// definition of the name. Waits for what the lookup does not handle there.
		break;
	}
}

// The identifier an expression starts with: under the name of a macro call, the callee of a call and the context of a member
static const VerseInc::CExprIdentifierUnresolved* GetHeadIdentifier(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node)
{
	const VerseInc::CExpressionBase* Head = &Node;
	while (Head != nullptr && !Head->HasAttributes())
	{
		const VerseInc::EAstNodeType NodeType = Head->GetNodeType();
		if (NodeType == VerseInc::EAstNodeType::Identifier_Unresolved)
		{
			const VerseInc::CExprIdentifierUnresolved& Identifier = static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Head);
			if (Identifier.Qualifier())
			{
				return nullptr;
			}
			if (!Identifier.Context())
			{
				return &Identifier;
			}
			Head = Identifier.Context().Get();
		}
		else if (NodeType == VerseInc::EAstNodeType::Invoke_Invocation)
		{
			Head = static_cast<const VerseInc::CExprInvocation&>(*Head).GetCallee().Get();
			if (Head == nullptr || GetTypeFormerCall(Context, Project, Scope, *Head) != ETypeFormerCall::None)
			{
				return nullptr;
			}
		}
		else if (NodeType == VerseInc::EAstNodeType::MacroCall)
		{
			Head = static_cast<const VerseInc::CExprMacroCall&>(*Head).Name().Get();
		}
		else
		{
			return nullptr;
		}
	}
	return nullptr;
}

const VerseInc::CExprIdentifierUnresolved* GetErrorHead(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node)
{
	const VerseInc::CExprIdentifierUnresolved* Head = GetHeadIdentifier(Context, Project, Scope, Node);
	if (Head == nullptr || Head == &Node || !HasVstNode(*Head) || Scope.bAttribute)
	{
		return nullptr;
	}

	// A word that is taken before any lookup is no use of a name
	if (IsNameTakenBeforeLookup(Context, *Head) || IsMacroWordNotCalled(Context, Scope.Scope, *Head)
		|| VerseInc::IsPlainIdentifier(*Head, Context.GetQueryData<FTypeFormerWords>()->TypeMacro)
		|| Context.GetQueryData<FTypeExpressionWords>()->SelfName.ToStringView() == Head->_Symbol.GetText())
	{
		return nullptr;
	}
	TQueryHandle<FDefinition> BodyFunction;
	if (GetOverriddenMembers(Context, Scope.Scope, *Head) != EOverriddenMembers::None || FindBodyFunction(Context, Scope, *Head, BodyFunction) != EBodyFunctionUse::None)
	{
		return nullptr;
	}
	const FIdentifierLookup Lookup = LookupIdentifier(Context, Scope.Scope, *Head);
	if (Lookup.Kind == EIdentifierLookupKind::Scope && Lookup.Resolved.Kind == EResolvedKind::Nothing)
	{
		// An unknown identifier, but for a name AnalyzeUnknownIdentifier leaves
		const FTypeExpressionWords& Words = *Context.GetQueryData<FTypeExpressionWords>();
		const bool bReserved = Words.ReservedNames.Contains(uLang::CUTF8String(Head->_Symbol.GetText()))
			|| (!Head->_bAllowReservedOperators && IsReservedOperatorSymbol(Words.Operators, Head->_Symbol.GetText()));
		return bReserved ? nullptr : Head;
	}
	if (Lookup.Kind != EIdentifierLookupKind::Scope || Lookup.Resolved.Kind != EResolvedKind::Definition)
	{
		return nullptr;
	}
	const FDefinition& Data = *Lookup.Resolved.Definition.Get();
	if (!IsSourceMember(Data) || Data.Kind != EDeclarationKind::Data || !IsModuleOrSnippet(*Data.Scope.Get()))
	{
		// TODO: a member of a class, of which the legacy compiler reports another glitch under a macro call
		return nullptr;
	}
	const EDataUse Use = GetDataUse(Context, Project, Scope, Lookup.Resolved.Definition);
	return Use == EDataUse::InitializedAfter || Use == EDataUse::NoTypeYet ? Head : nullptr;
}

PRAGMA_DISABLE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS
void AnalyzeTypeExpression(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExpressionBase& Node, FTypeExpression& Result)
{
	// As AnalyzeMacroCall, AnalyzeInvocation and the context of AnalyzeIdentifier of the legacy compiler, which analyze the
	// name, the callee and the context first: an error there is the expression's, and nothing else of it is analyzed
	if (const VerseInc::CExprIdentifierUnresolved* Head = GetErrorHead(Context, Project, Scope, Node))
	{
		FTypeExpression HeadType;
		AnalyzeTypeIdentifier(Context, Project, Scope, *Head, HeadType);
		if (HeadType.Kind != ETypeExpressionKind::NotHandled)
		{
			SetUnknownType(Context, Result);
		}
		return;
	}

	switch (Node.GetNodeType())
	{
	case VerseInc::EAstNodeType::Identifier_Unresolved:
		AnalyzeTypeIdentifier(Context, Project, Scope, static_cast<const VerseInc::CExprIdentifierUnresolved&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::Invoke_ArrayFormer:
		AnalyzeArrayTypeFormer(Context, Project, Scope, static_cast<const VerseInc::CExprArrayTypeFormer&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::Invoke_MapFormer:
		AnalyzeMapTypeFormer(Context, Project, Scope, static_cast<const VerseInc::CExprMapTypeFormer&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::Invoke_OptionFormer:
		AnalyzeOptionTypeFormer(Context, Project, Scope, static_cast<const VerseInc::CExprOptionTypeFormer&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::Invoke_Invocation:
		AnalyzeTypeInvocation(Context, Project, Scope, static_cast<const VerseInc::CExprInvocation&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::Invoke_Arrow:
		AnalyzeArrow(Context, Project, Scope, static_cast<const VerseInc::CExprArrow&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::MacroCall:
		AnalyzeTypeMacro(Context, Project, Scope, static_cast<const VerseInc::CExprMacroCall&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::Literal_Number:
	case VerseInc::EAstNodeType::Literal_Char:
	case VerseInc::EAstNodeType::Literal_String:
		AnalyzeTypeLiteral(Node, Result);
		break;
	case VerseInc::EAstNodeType::Definition:
		AnalyzeDefinitionInTypePosition(Context, Project, Scope, static_cast<const VerseInc::CExprDefinition&>(Node), Result);
		break;
	case VerseInc::EAstNodeType::Placeholder_:
		// As AnalyzePlaceholder (LSA:11881-11886): the node has the unknown type, of which what reads the type reports nothing
		if (!Scope.bAttribute && !Node.GetMappedVstNode().Member.IsNullOrEmpty())
		{
			ReportGlitch(Scope, Node, VerseLegacy::EDiagnostic::ErrSemantic_Placeholder);
			SetUnknownType(Context, Result);
		}
		break;
	default:
		// TODO: every other expression in type position, an operator, a call, a macro, a definition: ErrSemantic_ExpectedType
		// (GetFunctionTypes) after what the analysis of the expression itself reports. That analysis reads the types of the
		// definitions the expression names, signatures of overloads among them: it waits for the ring finder to follow what a
		// value in a type position names.
		break;
	}
	if (Result.Kind == ETypeExpressionKind::NotHandled)
	{
		// A form that is refused where the type of a declaration is written
		AnalyzeUnsupportedInTypePosition(Context, Scope, Node, Result);
	}
}
PRAGMA_RESTORE_SWITCH_UNHANDLED_ENUM_CASE_WARNINGS

void TypeExpressionQuery(IQueryContext& Context, TOutputHandle<FTypeExpression> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FScope> Scope, SAstNodeRef Expression)
{
	const VerseInc::CExpressionBase* Node = Expression.Get();
	check(Node != nullptr);

	// Of a member of a class, struct or interface from the class's scope, as AnalyzeMemberDefinitions guards it (LSA:4778-4789)
	FTypeExpression Result;
	FFunctionState ClassFunction;
	FTypeExpressionScope ExpressionScope;
	FGlitchList Glitches;
	if (GetMemberScope(Context, Project, Scope, Expression, ClassFunction, ExpressionScope))
	{
		ExpressionScope.Glitches = &Glitches;
		AnalyzeTypeExpression(Context, Project, ExpressionScope, *Node, Result);
		if (Result.Kind == ETypeExpressionKind::NotHandled)
		{
			// What reads the type of a declaration makes the unknown type of what is no type (GetFunctionTypes, GetTypeTypes)
			AnalyzeValueInTypePosition(Context, ExpressionScope, *Node, Result);
		}
	}

	FinalizeWithGlitches(OutHandle, MoveTemp(Result), MoveTemp(Glitches));
}
