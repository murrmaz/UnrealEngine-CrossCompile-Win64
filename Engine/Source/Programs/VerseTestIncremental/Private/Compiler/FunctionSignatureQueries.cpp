// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Compiler/FunctionSignatureQueries.h"

#include "Compiler/AccessLevelQueries.h"
#include "Compiler/Ast/Expression.h"
#include "Compiler/AvailableQueries.h"
#include "Compiler/DeclarationQueries.h"
#include "Compiler/ExpressionAnalysis.h"
#include "Compiler/Legacy/Parser/ReservedSymbols.h"
#include "Compiler/Legacy/SourceProject/UploadedAtFNVersion.h"
#include "Compiler/LocalFunctionAnalysis.h"
#include "Compiler/LookupQueries.h"
#include "Compiler/ModuleQueries.h"
#include "Compiler/ScopeQueries.h"
#include "Compiler/TypeApplicationAnalysis.h"
#include "Compiler/TypeDeclarationQueries.h"
#include "Compiler/TypeExpressionQueries.h"
#include "Compiler/TypePositionValueQueries.h"
#include "Compiler/TypeRelations.h"
#include "QueryEngine/OffsetPtr.h"
#include "QueryEngine/QueryRegistry.h"

#include "Algo/Count.h"
#include "Misc/AssertionMacros.h"
#include "Templates/UnrealTemplate.h"

#include "uLang/Common/Text/UTF8StringBuilder.h"

// LSA: Legacy/SemanticAnalyzer/LegacySemanticAnalyzer.cpp

// 1 - initial version
// 2 - the types of the parameters and the return type are analyzed in the function's scope, where they see its type variables
// 3 - the type variables of a `where`
// 4 - a function with no return type whose body is a class: a parametric type
// 5 - the parameters are analyzed in the legacy compiler's order: a use of a `where` variable before its type constrains its bound.
//     Two type parameters of one name are not handled. A parameter has its definition's node; no constructor flag.
// 6 - a parametric type that may be used while its own body is analyzed is not handled
// 7 - a parametric type whose class macro ValidateMacroForm rejects is not handled
// 8 - the class of a parametric type has its name, as GetFunctionBodyMacroName
// 9 - names are looked up from the scope the function is written in, and the version is of that scope's package
// 10 - a function of a package with a compat constraint root is not handled
// 11 - a function in the body of a `module{..}`: its uses are looked for in the modules `module{..}` definitions make too
// 12 - the uses of a parametric type are followed a definition at a time, a member of a `module{..}` body by itself
// 13 - the parameters and type variables are the definitions of the function's scope, which the names in the signature are
//      looked up from; what the analysis knows of a type variable is found by its definition
// 14 - a function in a scope that a `using` that is not handled adds to is not handled
// 15 - a function or a parameter whose name has a qualifier has its signature: no lookup reads the qualifier of a definition
// 16 - the definitions a function's scope has of a name are asked for the scope's package
// 17 - the generated name of a parameter with no name is tested against generated names alone
// 18 - a method of a class, struct or interface has its signature, looked up from the function's scope in the class's, in the
//      class of a parametric type with the function's type variables; a method with no return type is not handled
// 19 - the named part of a parameter tuple starts after the last parameter with no name
// 20 - a method of the class of a parametric type sees the generated names of the function's parameters
// 21 - what the analysis reports is added to the glitch list of the scope it runs in
// 22 - a parameter with attributes is made all the same; a parameter's type that is no type is the unknown type
// 23 - each parameter that is malformed is reported, and what is on the left of a `where` in a parameter that is a function
// 24 - a parametric type that may be used in its own body says that it is not handled for that
// 25 - a parameter is used before its type only while the parameters of its own signature are analyzed
// 26 - reports a second `constructor` on the function's name, and `suspends` with `decides`
// 27 - the effects of a function are handled of a package uploaded before 31.00
// 28 - a function with no return type whose body is a union: a parametric type
// 29 - the name of a variant of a parametric union is no use of a definition of that name
// 30 - a function with no return type reports each parameter that is no type parameter; one whose body is no class is
//      NoReturnType and keeps its parameters, a method too
// 31 - a function of a module with no return type whose body is a type expression returns the type of types of what the
//      body denotes
// 32 - a constructor function has a signature: with a return type as any function, with none the class of the archetype
//      its body is
// 33 - a function with no return type whose body makes its type of what the function itself returns is reported
// 34 - a constructor function with no return type in a package whose role is external is not handled
// 35 - a return type that is a `block{..}` is reported
// 36 - reports a parameter whose left side names no definition
// 37 - a function written in a body with no return type whose body is a `class`, `struct` or `interface` macro has its
//      signature: the macro makes no class there, and nothing flows into the return types
// 38 - as 37 of an `enum`, a `union` and a `module` macro
// 39 - a function of a package with a compat constraint root is analyzed
// 40 - a function written in a body with no return type, with type variables, whose body is a type expression
// 41 - a parametric type that is used in what its body's analysis runs has its signature
// 42 - where the names are checked, the type of a type variable of a `where` is held against what the parameters it is an
//      argument of require
// 43 - the negative return type of a parametric class that a member of its own class calls is `type`
// 44 - the negative return type of a parametric union is `type` where the union is in a ring of bodies
// 45 - in the signature of a member of the class of a parametric type, a call of that type with an argument of a `where`
//      type variable not analyzed yet is not handled, and data of a module written after has its type
// 46 - a function written in a body with no return type and no parameter, whose body is a type expression with no call of a function
// 47 - in a signature, a call of another function of a ring that the signature of a method closes is not handled, and a
//      use of a type variable of a `where` after its type was reported as not what a parameter requires is not reported
// 48 - a function written in a body with no return type whose body is a type expression with `void` in it is not handled
// 49 - a function with no parameter whose body is a class, struct or interface with no super type written has its
//      signature: the class is not parametric, and the type of types it returns is castable unless it is a struct
// 50 - the return type of a function with no return type whose body is a type expression is the type of the body with a
//      type applied to it, where `void` is `true`, also of one written in a body
// 51 - in a signature, a call of a function with no parameter whose body is a class keeps `castable` as a type argument
// 52 - the negative return type of a function whose class is in a ring of the bodies of several functions is `type`;
//      a call in that ring that does not meet what the parameter it is given to requires is not handled, and one of a
//      function with no parameter that the signature of a method closes the ring with is of that function's class
// 53 - the signature of a function written in a body is analyzed with the functions of the body written before it
// 54 - a type variable of a `where` whose type is made of a function taken as a type is not handled
// 55 - the negative bound of a type variable of a `where` is the bound of the parameter of a parametric type the
//      variable is given to, with no alias, where the type as written is an alias of it
// 56 - a function with no parameter whose body is a class with super types has a signature: castable where the names
//      of the super types lead up to no built-in class; so has one whose body is a union
// 57 - a parameter with no type is of the unknown type
// 58 - a function of square brackets is analyzed as any other; a parameter with no type is of the unknown type
// 59 - a function with no return type whose types are made of themselves and that is called in the types of other
//      definitions alone has the kind MadeOfItself, and nothing is reported of its definition
// 60 - a function of square brackets is analyzed as any other
// 61 - the qualifier of a parameter's name that is a name nothing is found of is reported
// 62 - a type variable of a `where` with no name, or whose left side names no definition, has a generated name; one that
//      is a function is reported; a second variable of one name is a variable of its own
// 63 - a type variable of a `where` bounded by a type that is made of the variable itself is reported, and has no such bounds
// 64 - a parameter whose left side names no definition is a parameter with a generated name, of the types of its value domain
// 65 - a parametric type with a `where` whose type variables nothing else in the function names
// 66 - a function with no return type whose body is a class, an instance of a parametric class or an alias of one
//      returns the type type the body has as a value in the function's scope
// 67 - of what the body of a function with no return type names, a module runs no definition, and from a body that is a
//      type a class, struct or interface runs its super types alone and a union nothing
// 68 - a function of a module with no return type and no type variable, whose body is a type and calls no function, has
//      its return types
// 69 - a qualifier of a parameter that nothing is found of is not reported here
// 70 - has the types of the defaults of the parameters of a parameter that is a function
// 71 - of a function with no type variable, a call with no argument in the body is no call that makes an instance, and
//      the function of a class that the body names runs its signature and super types alone
// 72 - what the body of a function with no return type names is followed to the modules of the scopes around the name and
//      those they use, and to every module only from a definition that names a module or has a path
// 73 - the key of a map type in the body of a function with no return type is not kept for the check made once the
//      types exist: the analysis of the body reports it
// 74 - a parameter that is no definition, and what is no definition after a `where`, is reported and is no parameter
//      and no type variable of a function with a return type, which has the others; its place in the parameter type is
//      the unknown type
// 75 - an entry of a `where` that is no definition is reported, and the function has its signature all the same
// 76 - a function of a module with no return type and no parameter whose body is one call of a parametric class returns
//      the type of types of that instance; a call with an argument is no use of a function of the name with no parameter
// 77 - a function whose context is a tuple has its signature: it is no extension method and has no parameter of the
//      context
// 78 - `var F()` with a return type is reported and has its signature as any function
// 79 - a type variable of a `where` whose bound is no type, or is an error, is of the unknown type, and the function has
//      its signature
// 80 - what is no definition after a `where` leaves a function with no return type its signature too
// 81 - a parametric type whose name with its parameters is too long for a symbol is an error
// 82 - a constructor function whose body is the archetype of a call of a parametric class, `c(int){..}`, has its return
//      types: the instance the call is of
// 83 - a function with the function of a `type{..}` of its own name in its parameters or its return type, as the function
//      of a `type{..}` has, has its signature where no argument is of the parameter types of both
// 84 - reports a function with a type variable whose effects have no `dictates`, in a package that cannot access
//      `epic_internal` (3502)
static constexpr uint32 GFunctionSignatureAnalysisVersion = 84;

// 1 - initial version. What the query outputs is AnalyzeFunctionSignature's, whose changes are those of the version above.
// 2 - a method of a class, struct or interface is not handled
// 3 - a method of a class, struct or interface that is not the class of a parametric type has its signature
// 4 - a method of the class of a parametric type has its signature, with the type variables of the function's signature
// 5 - the glitches of the signature are the metadata of the output
// 6 - the output has how far the function's scope counted the names it generated
// 7 - the output has the effects
// 8 - a function written in a body has its signature, with the type variables of the functions around it
// 9 - a parametric union with a variant of the union itself, `r(t)` in `r(t:type) := union{..}`, has its return types
static constexpr uint32 GFunctionSignatureQueryVersion = 9;

// 1 - initial version
static constexpr uint32 GFunctionUsedInBodyVersion = 1;

// From the reserved symbols of the legacy compiler, and as GenerateUnnamedParamName and CIntrinsicSymbols::Initialize of it
static FFunctionSignatureWords MakeFunctionSignatureWords()
{
	using VerseLegacy::EReservedSymbol;
	using VerseLegacy::GetReservedSymbol;

	FFunctionSignatureWords Words;
	Words.ClosedClass = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::Closed));
	Words.ConstructorClass = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::Constructor));
	Words.TypeMacro = uLang::CUTF8String(GetReservedSymbol(EReservedSymbol::Type));
	for (const EReservedSymbol Symbol : {EReservedSymbol::Class, EReservedSymbol::Struct, EReservedSymbol::Interface})
	{
		Words.ClassMacros.Add(uLang::CUTF8String(GetReservedSymbol(Symbol)));
	}
	Words.UnnamedParameter = "__unnamed_parameter";
	for (const char* Operator : {"operator'()'", "operator'?'", "prefix'-'"})
	{
		Words.ImplicitOperators.Add(Operator);
	}
	for (const char* Prefix : {"operator'.", "operator'array.", "operator'map."})
	{
		Words.FieldOperatorPrefixes.Add(Prefix);
	}
	Words.FieldOperatorSuffix = "'";

	return Words;
}

uLang::CUTF8String GetFunctionBodyMacroName(const uLang::CUTF8String& FunctionName, TConstArrayView<FFunctionParam> Params)
{
	uLang::CUTF8StringBuilder Builder;
	Builder.Append(FunctionName);
	Builder.Append('(');
	const char* Separator = "";
	for (const FFunctionParam& Param : Params)
	{
		Builder.Append(Separator);
		Builder.Append((Param.ImplicitParam.IsNullOrEmpty() ? Param.Name : Param.ImplicitParam.Get()->Name).ToStringView());
		Separator = ",";
	}
	Builder.Append(')');
	return Builder.MoveToString();
}

bool GetClassName(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Class, uLang::CUTF8String& OutName)
{
	const FDefinition& Declaration = *Class.Get();
	if (Declaration.Kind != EDeclarationKind::Function)
	{
		OutName = Declaration.Name;
		return true;
	}

	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Class).Get();
	if (Signature.Kind != EFunctionSignatureKind::HasSignature || !Signature.bParametricTypeScope)
	{
		// TODO: a parametric type whose signature is not handled (FunctionSignatureQuery)
		return false;
	}
	OutName = GetFunctionBodyMacroName(Declaration.Name, Signature.Params);
	return true;
}

TQueryHandle<FType> GetParametricClassType(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Function)
{
	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Function).Get();
	if (Signature.Kind != EFunctionSignatureKind::HasSignature || !Signature.bParametricTypeScope)
	{
		// TODO: a parametric type whose signature is not handled (FunctionSignatureQuery)
		return TQueryHandle<FType>();
	}
	const TQueryHandle<FType> ReturnType = GetNormalType(Signature.PositiveType.Get()->ReturnType);
	const FTypeType* TypeType = ReturnType.IsNullOrEmpty() ? nullptr : ReturnType.Get()->As<FTypeType>();
	const TQueryHandle<FType> ClassType = TypeType != nullptr ? GetNormalType(TypeType->PositiveType) : TQueryHandle<FType>();
	const FClassType* Class = ClassType.IsNullOrEmpty() ? nullptr : ClassType.Get()->As<FClassType>();
	return Class != nullptr && Class->Definition.Declaration == Function ? ClassType : TQueryHandle<FType>();
}

void AddFunctionSignatureAnalysis(FQueryRegistration& Registration)
{
	Registration.AddVersion(GFunctionSignatureAnalysisVersion)
		.AddData(MakeFunctionSignatureWords());
}

static void RegisterFunctionSignatureQueries(IQuerySession& Session)
{
	AddTypeExpressionAnalysis(Session.RegisterQuery(&FunctionSignatureQuery, "FunctionSignatureQuery").AddVersion(GFunctionSignatureQueryVersion));
	AddTypeExpressionAnalysis(Session.RegisterQuery(&BodyNameEdgesQuery, "BodyNameEdgesQuery").AddVersion(GFunctionUsedInBodyVersion));
	AddTypeExpressionAnalysis(Session.RegisterQuery(&FunctionUsedInBodyQuery, "FunctionUsedInBodyQuery").AddVersion(GFunctionUsedInBodyVersion));
}
static const FQueryRegistrar GFunctionSignatureQueriesRegistrar(&RegisterFunctionSignatureQueries);


// As InterpretMacroClauseAsExpression of Clause, which is no code block (LSA:11854-11878): the one expression, or a tuple
// of them
static uLang::TSRef<VerseInc::CExpressionBase> MakeClauseExpression(const VerseInc::CExprMacroCall::CClause& Clause)
{
	if (Clause.Exprs().Num() == 1)
	{
		return Clause.Exprs()[0];
	}
	uLang::TSRef<VerseInc::CExprMakeTuple> Tuple = uLang::TSRef<VerseInc::CExprMakeTuple>::New(Clause.Exprs().Num());
	for (const uLang::TSRef<VerseInc::CExpressionBase>& Expr : Clause.Exprs())
	{
		Tuple->AppendSubExpr(uLang::TSRef<VerseInc::CExpressionBase>(Expr));
	}
	return Tuple;
}

// The functions of the name Name of the `type{..}` macros at and under Node that are in no other `type{..}`, into
// OutFunctions. False if a `type{..}` there defines the name another way, or in the default of a parameter, or one of the
// functions has a `type{..}` in it that defines the name.
static bool CollectInnerFunctionsOfName(const VerseInc::CAstNode& Node, const uLang::CUTF8String& TypeMacro, const uLang::CUTF8String& Name, TArray<const VerseInc::CExprDefinition*>& OutFunctions)
{
	if (Node.GetNodeType() == VerseInc::EAstNodeType::Definition)
	{
		// A default is analyzed as a value is
		const VerseInc::CExprDefinition& Param = static_cast<const VerseInc::CExprDefinition&>(Node);
		const TArray<uLang::CUTF8String> Names{Name};
		return (!Param.Value() || !DefinesInInnerType(*Param.Value(), TypeMacro, Names))
			&& (!Param.Element() || CollectInnerFunctionsOfName(*Param.Element(), TypeMacro, Name, OutFunctions))
			&& (!Param.ValueDomain() || CollectInnerFunctionsOfName(*Param.ValueDomain(), TypeMacro, Name, OutFunctions));
	}
	if (Node.GetNodeType() == VerseInc::EAstNodeType::MacroCall && VerseInc::IsPlainIdentifier(*static_cast<const VerseInc::CExprMacroCall&>(Node).Name(), TypeMacro))
	{
		const TArray<uLang::CUTF8String> Names{Name};
		if (!DefinesInInnerType(Node, TypeMacro, Names))
		{
			return true;
		}
		const VerseInc::CExprMacroCall& MacroCall = static_cast<const VerseInc::CExprMacroCall&>(Node);
		if (MacroCall.Clauses().Num() != 1 || MacroCall.Clauses()[0].Exprs().Num() != 1 || MacroCall.Clauses()[0].Exprs()[0]->GetNodeType() != VerseInc::EAstNodeType::Definition)
		{
			return false;
		}
		const VerseInc::CExprDefinition& Function = static_cast<const VerseInc::CExprDefinition&>(*MacroCall.Clauses()[0].Exprs()[0]);
		const VerseInc::CExpressionBase* Element = Function.Element().Get();
		if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation || !Function.ValueDomain() || Function.Value())
		{
			return false;
		}
		const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Element);
		if (!Invocation.GetCallee() || !VerseInc::IsPlainIdentifier(*Invocation.GetCallee(), Name) || !Invocation.GetArgument()
			|| DefinesInInnerType(*Invocation.GetArgument(), TypeMacro, Names) || DefinesInInnerType(*Function.ValueDomain(), TypeMacro, Names))
		{
			return false;
		}
		OutFunctions.Add(&Function);
		return true;
	}

	bool bHandled = true;
	Node.VisitChildrenLambda([&bHandled, &TypeMacro, &Name, &OutFunctions](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		bHandled = bHandled && CollectInnerFunctionsOfName(Child, TypeMacro, Name, OutFunctions);
	});
	return bHandled;
}

namespace
{
// As SParamType of the legacy compiler
struct FParamType
{
	TQueryHandle<FType> NegativeType;
	TQueryHandle<FType> PositiveType;
};

// As SDefinitionElementAnalysis of the legacy compiler, of a parameter
struct FParamElement
{
	const VerseInc::CExprIdentifierUnresolved* Identifier = nullptr;

	// Of a parameter that is a function, `G(:int):int`
	const VerseInc::CExprInvocation* Invocation = nullptr;

	// The left side names no definition
	bool bMalformed = false;
};

// As SParamsInfo::_ExplicitIndex and _FirstNamedIndex of the legacy compiler while the definitions of the parameters are made
struct FParamDefinitions
{
	int32 ExplicitIndex = 0;
	int32 FirstNamedIndex = INDEX_NONE;

	// A parameter that is an error was reported, after which the legacy compiler goes on: the signature is not handled
	bool bError = false;

	// A parameter that is no definition was reported and made no parameter
	bool bSkipped = false;
};

// As HasAttributeClassHack of the legacy compiler
bool HasAttributeClassHack(const VerseInc::CExpressionBase& Attributed, const uLang::CUTF8String& ClassName)
{
	for (const VerseInc::SAttribute& Attribute : Attributed._Attributes)
	{
		if (IsAttributeHack(Attribute, ClassName))
		{
			return true;
		}
	}
	return false;
}

// As AddParamNames, of parameters that may be the left of a `where`
static void AddParamNamesLeftOfWhere(const VerseInc::CExpressionBase& Param, TArray<uLang::CUTF8String>& Names)
{
	if (Param.GetNodeType() == VerseInc::EAstNodeType::Definition_Where)
	{
		if (const VerseInc::CExpressionBase* Lhs = static_cast<const VerseInc::CExprWhere&>(Param).Lhs().Get())
		{
			AddParamNamesLeftOfWhere(*Lhs, Names);
		}
	}
	else if (Param.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
	{
		for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(Param).GetSubExprs())
		{
			AddParamNamesLeftOfWhere(*SubExpr, Names);
		}
	}
	else
	{
		AddParamNames(Param, Names);
	}
}

// The number of identifiers of Name under Node and in the attributes there
int32 CountIdentifiers(const VerseInc::CAstNode& Node, const uLang::CUTF8String& Name)
{
	int32 Count = 0;
	if (Node.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved
		&& uLang::CUTF8String(static_cast<const VerseInc::CExprIdentifierUnresolved&>(Node)._Symbol.GetText()) == Name)
	{
		++Count;
	}
	if (const VerseInc::CExpressionBase* Expression = Node.AsExpression())
	{
		for (const VerseInc::SAttribute& Attribute : Expression->_Attributes)
		{
			Count += CountIdentifiers(*Attribute._Expression, Name);
		}
	}
	Node.VisitChildrenLambda([&Count, &Name](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		Count += CountIdentifiers(Child, Name);
	});
	return Count;
}

// The number of calls of Name, a plain name, under Node
static int32 CountCalls(const VerseInc::CAstNode& Node, const uLang::CUTF8String& Name)
{
	int32 Count = 0;
	if (Node.GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation)
	{
		const VerseInc::CExpressionBase* Callee = static_cast<const VerseInc::CExprInvocation&>(Node).GetCallee().Get();
		if (Callee != nullptr && VerseInc::IsPlainIdentifier(*Callee, Name))
		{
			++Count;
		}
	}
	Node.VisitChildrenLambda([&Count, &Name](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		Count += CountCalls(Child, Name);
	});
	return Count;
}

// The number of calls of Name, a plain name, under Node and in the attributes there, that have an argument: a function of
// the name that has a parameter is written so too
static int32 CountCallsWithArguments(const VerseInc::CAstNode& Node, const uLang::CUTF8String& Name)
{
	int32 Count = 0;
	if (Node.GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation)
	{
		const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(Node);
		const VerseInc::CExpressionBase* Callee = Invocation.GetCallee().Get();
		const VerseInc::CExpressionBase* Argument = Invocation.GetArgument().Get();
		const bool bNoArgument = Argument == nullptr
			|| (Argument->GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple && static_cast<const VerseInc::CExprMakeTuple&>(*Argument).GetSubExprs().IsEmpty());
		if (Callee != nullptr && !bNoArgument && VerseInc::IsPlainIdentifier(*Callee, Name))
		{
			++Count;
		}
	}
	if (const VerseInc::CExpressionBase* Expression = Node.AsExpression())
	{
		for (const VerseInc::SAttribute& Attribute : Expression->_Attributes)
		{
			Count += CountCallsWithArguments(*Attribute._Expression, Name);
		}
	}
	Node.VisitChildrenLambda([&Count, &Name](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		Count += CountCallsWithArguments(Child, Name);
	});
	return Count;
}

// Whether a definition under Node has a value: a default of a parameter
static bool HasDefault(const VerseInc::CAstNode& Node)
{
	bool bFound = Node.GetNodeType() == VerseInc::EAstNodeType::Definition && static_cast<const VerseInc::CExprDefinition&>(Node).Value();
	Node.VisitChildrenLambda([&bFound](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		bFound = bFound || HasDefault(Child);
	});
	return bFound;
}

// The number of calls of Name in the types of Definition, a definition of a module or of a class: the value domain of
// data, the parameters and the return type of a function that has one, and those of the definitions of a class, struct or
// interface that is no parametric type. The legacy compiler analyzes these before the body of any function. None of a
// function with a default.
static int32 CountCallsInTypes(IQueryContext& Context, const VerseInc::CExprDefinition& Definition, const uLang::CUTF8String& Name)
{
	if (Definition.ValueDomain())
	{
		if (!Definition.Element() || HasDefault(*Definition.Element()))
		{
			return 0;
		}
		return CountCalls(*Definition.Element(), Name) + CountCalls(*Definition.ValueDomain(), Name);
	}
	if (!Definition.Value() || Definition.Value()->GetNodeType() != VerseInc::EAstNodeType::MacroCall
		|| !Definition.Element() || Definition.Element()->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved)
	{
		return 0;
	}
	const VerseInc::CExprMacroCall& MacroCall = static_cast<const VerseInc::CExprMacroCall&>(*Definition.Value());
	int32 Count = 0;
	switch (GetDefinitionMacro(Context, MacroCall))
	{
	case EDefinitionMacro::Class:
	case EDefinitionMacro::Struct:
	case EDefinitionMacro::Interface:
		if (MacroCall.Clauses().Num() > 0)
		{
			for (const VerseInc::CExpressionBase* Member : MacroCall.Clauses().Last().Exprs())
			{
				// A type written in a class is not made
				if (Member->GetNodeType() == VerseInc::EAstNodeType::Definition && static_cast<const VerseInc::CExprDefinition&>(*Member).ValueDomain())
				{
					Count += CountCallsInTypes(Context, static_cast<const VerseInc::CExprDefinition&>(*Member), Name);
				}
			}
		}
		break;
	case EDefinitionMacro::None:
	case EDefinitionMacro::Enum:
	case EDefinitionMacro::Union:
	case EDefinitionMacro::Module:
	default:
		break;
	}
	return Count;
}

// Adds the name of each identifier under Node and in the attributes there, once
static void AddIdentifierNames(const VerseInc::CAstNode& Node, TArray<uLang::CUTF8String>& OutNames)
{
	if (Node.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
	{
		OutNames.AddUnique(uLang::CUTF8String(static_cast<const VerseInc::CExprIdentifierUnresolved&>(Node)._Symbol.GetText()));
	}
	if (const VerseInc::CExpressionBase* Expression = Node.AsExpression())
	{
		for (const VerseInc::SAttribute& Attribute : Expression->_Attributes)
		{
			AddIdentifierNames(*Attribute._Expression, OutNames);
		}
	}
	Node.VisitChildrenLambda([&OutNames](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		AddIdentifierNames(Child, OutNames);
	});
}

// Whether a path is written under Node or in the attributes there
static bool HasPath(const VerseInc::CAstNode& Node)
{
	if (Node.GetNodeType() == VerseInc::EAstNodeType::Literal_Path || Node.GetNodeType() == VerseInc::EAstNodeType::PathPlusSymbol)
	{
		return true;
	}
	bool bPath = false;
	if (const VerseInc::CExpressionBase* Expression = Node.AsExpression())
	{
		for (const VerseInc::SAttribute& Attribute : Expression->_Attributes)
		{
			bPath = bPath || HasPath(*Attribute._Expression);
		}
	}
	Node.VisitChildrenLambda([&bPath](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
	{
		bPath = bPath || HasPath(Child);
	});
	return bPath;
}

// The modules whose members a name of Names, the identifiers written in Definition, may mean: the modules of the scopes
// around the definition and those the scopes use, as the walk of CScope::ResolveDefinition. False if a name may mean a
// member of any module of ProjectModules: a path is written there, a `using` around it is not handled, or one of the names
// is that of a module or of a module alias, which what is written after a dot or under a qualifier is a member of.
static bool GetModulesInScope(IQueryContext& Context, const TArray<TQueryHandle<FModuleMembers>>& ProjectModules, const FDefinition& Definition,
	const TArray<uLang::CUTF8String>& Names, TArray<TQueryHandle<FModuleMembers>>& OutModules)
{
	if (HasPath(*Definition.Node.Get()))
	{
		return false;
	}
	for (const TQueryHandle<FModuleMembers>& Module : ProjectModules)
	{
		for (const uLang::CUTF8String& Name : Names)
		{
			const FModuleMember* Member = FindMember(*Module.Get(), Name);
			if (Member != nullptr && (Member->bSubmodule || Member->bModuleDefinition || Member->Declarations.ContainsByPredicate([](const TQueryHandle<FDefinition>& Declaration)
				{ return Declaration.Get()->Kind == EDeclarationKind::Module || Declaration.Get()->Kind == EDeclarationKind::Import; })))
			{
				return false;
			}
		}
	}
	for (TQueryHandle<FScope> Scope = Definition.Scope; !Scope.Identity.IsZero(); Scope = Scope.Get()->Parent)
	{
		if (!Scope.Get()->Module.Identity.IsZero())
		{
			OutModules.AddUnique(Context.Execute(ModuleMembersQuery, Scope.Get()->Module));
		}
		const TQueryHandle<FUsingScopes>& UsingScopes = Scope.Get()->UsingScopes;
		if (!UsingScopes.Identity.IsZero())
		{
			if (UsingScopes.Get()->bNotHandled)
			{
				return false;
			}
			for (const TQueryHandle<FModuleParts>& Using : UsingScopes.Get()->Modules)
			{
				OutModules.AddUnique(Context.Execute(ModuleMembersQuery, Using));
			}
		}
	}
	return true;
}

// Where a function is named outside its own definition
enum class EOutsideUses : uint8
{
	None,

	// As the callee of a call in the types of other definitions alone
	InTypes,

	NotHandled,
};

// What a part of the body of a function with no return type has of the function's own name
enum class ESelfCall : uint8
{
	// Nothing of the name
	None,

	// The part is a call of the function with its own type parameters as the arguments
	Call,

	// Such calls are in the part, each under type formers alone: the type the part denotes is made of what the function returns
	UnderTypeFormer,

	// Any other use of the name
	NotHandled,
};

// Of an operand of a type former
static ESelfCall UnderTypeFormer(ESelfCall Operand)
{
	return Operand == ESelfCall::Call ? ESelfCall::UnderTypeFormer : Operand;
}

// Of a type former with the operands First and Second, each as UnderTypeFormer has it
static ESelfCall UnderTypeFormer(ESelfCall First, ESelfCall Second)
{
	if (First == ESelfCall::NotHandled || Second == ESelfCall::NotHandled)
	{
		return ESelfCall::NotHandled;
	}
	return First == ESelfCall::None ? Second : First;
}

// What AnalyzeFunctionDefinition and its type task do to make a function's signature
struct FSignatureAnalysis
{
	IQueryContext& Context;
	const TQueryHandle<FDesugaredProject>& Project;

	// Where the function's definition is
	const FTypeExpressionScope& Scope;

	const VerseInc::CExprDefinition& DefinitionAst;

	// Null of the function of a `type{..}`
	const TQueryHandle<FDefinition>& Declaration;

	const FFunctionSignatureWords& Words;
	const FBuiltInTable& Table;
	FFunctionSignature& Result;

	// What is known of the function's definitions. Its type variables are those of each `where`, then those of the explicit type
	// parameters (SParamsInfo::_ImplicitParams).
	FFunctionState& State;

	// The parameters and type variables the function's scope has
	TQueryHandle<FFunctionMembers> Members;

	// Of the type variables of each `where`, which are the first of State
	TArray<TOutputHandle<FTypeVariableType>> ImplicitParamOutputs;

	// As SParamsInfo::_ExplicitIndex and _ImplicitIndex: which parameter, and which type variable of a `where`, is next
	int32 ExplicitIndex = 0;
	int32 ImplicitIndex = 0;

	// As CScope::_NextUniqueSymbolId of the function
	uint64 NextUniqueSymbolId = 0;

	// Of the definition's left side (TryAnalyzeDefinitionLhs)
	const VerseInc::CExprInvocation* InvocationAst = nullptr;
	const VerseInc::CExprIdentifierUnresolved* IdentifierAst = nullptr;

	// `(Lhs).Name(Rhs)`: the two, else empty
	TArray<const VerseInc::CExpressionBase*> ExtensionParams;

	// No return type and no `<constructor>`
	bool bParametricType = false;

	// As bMarkedAsConstructor (IsMarkedAsConstructor)
	bool bMarkedAsConstructor = false;

	FEffectSet Effects;
	bool bClosed = false;

	// The functions of the `type{..}` macros in the parameters and the return type that have the function's name
	TArray<const VerseInc::CExprDefinition*> InnerFunctionsOfName;

	// The function's scope, with what is known of its definitions
	FTypeExpressionScope GetTypeScope()
	{
		return Scope.MakeFunctionScope(State);
	}

	// As GenerateUnnamedParamName
	uLang::CUTF8String GenerateUnnamedParamName()
	{
		// As GenerateUniqueName: until nothing the function's scope sees has the name. The name is a generated symbol
		// (CSymbolTable::AddChecked with bIsGenerated), which is no symbol of an identifier of the source that has its text: a
		// definition the source names so is not found. Of generated names the scope sees those of the parameters of the
		// function and of each function around it.
		for (;;)
		{
			const uLang::CUTF8String Name("__dupe_%s_%llu", Words.UnnamedParameter.AsCString(), static_cast<unsigned long long>(NextUniqueSymbolId++));
			bool bGenerated = false;
			for (const FFunctionState* Function = &State; Function != nullptr && !bGenerated; Function = Function->Enclosing)
			{
				bGenerated = Function->GeneratedNames.Contains(Name);
			}
			if (!bGenerated)
			{
				State.GeneratedNames.Add(Name);
				return Name;
			}
		}
	}

	TOutputHandle<FTypeVariableType> CreateTypeVariableHandle(const uLang::CUTF8String& Name)
	{
		const int32 Index = static_cast<int32>(Algo::CountIf(State.TypeVariables, [&Name](const FFunctionTypeVariable& TypeVariable) { return TypeVariable.Name == Name; }));
		// The key of a type variable: the node of the function's definition, the name, and how many variables of the name the function has before it
		return Context.CreateHandle<FTypeVariableType>(MakeAstNodeRef(Scope.Root, DefinitionAst).Id, Name, Index);
	}

	// The definition the function's scope has of ParamAst. Null if it has none: a parameter with no name.
	TQueryHandle<FDefinition> FindDefinition(const SAstNodeRef& ParamAst) const
	{
		for (const FFunctionMember& Member : Members.Get()->Members)
		{
			if (Member.Node.Hash == ParamAst.Id.Hash)
			{
				return Member.Definition;
			}
		}
		return TQueryHandle<FDefinition>();
	}

	// How many definitions of the name the function and the functions it is in the signature of have
	int32 CountFunctionDefinitions(const uLang::CUTF8String& Name)
	{
		int32 Count = 0;
		for (TQueryHandle<FScope> FunctionScope = State.Scope; FunctionScope.Get()->Kind == EScopeKind::Function; FunctionScope = FunctionScope.Get()->Parent)
		{
			// For the scope's package, as RequireUnambiguousDefinition (LSA:4911)
			Count += Context.Execute(ScopeDefinitionsQuery, FunctionScope, Name, FQualifier(), FunctionScope.Get()->Package).Get()->Definitions.Num();
		}
		return Count;
	}

	// As TryAnalyzeDefinitionLhs for a parameter. False if not handled.
	// bReportAttributes: the parameter's definition is being made, of the function itself (CreateExplicitParamDataDefinition).
	bool AnalyzeParamElement(const VerseInc::CExprDefinition& ParamAst, FParamElement& OutElement, bool bReportAttributes = false)
	{
		const VerseInc::CExpressionBase* Element = ParamAst.Element().Get();
		if (Element->GetNodeType() == VerseInc::EAstNodeType::Definition_Var || Element->GetNodeType() == VerseInc::EAstNodeType::Definition_Live)
		{
			// TODO: ErrSemantic_Unimplemented, "mutable parameters are not yet implemented" (CreateExplicitParamDataDefinition), and a live parameter
			return false;
		}
		if (Element->GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation)
		{
			OutElement.Invocation = static_cast<const VerseInc::CExprInvocation*>(Element);
			if (OutElement.Invocation->_CallsiteBracketStyle == VerseInc::CExprInvocation::EBracketingStyle::SquareBrackets)
			{
				// TODO: ErrSemantic_SquareBracketFuncDefsDisallowed
				return false;
			}
			Element = OutElement.Invocation->GetCallee().Get();
		}
		if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved)
		{
			// TODO: ErrSemantic_MalformedParameter of a type variable of a `where` (CreateImplicitParamTypeVariable)
			OutElement.bMalformed = true;
			return false;
		}
		OutElement.Identifier = static_cast<const VerseInc::CExprIdentifierUnresolved*>(Element);
		if (OutElement.Identifier->Context())
		{
			// TODO: a parameter with a context (TryAnalyzeDefinitionLhs)
			return false;
		}

		// The qualifier of the parameter's name is analyzed in a task of its own, in the function (LSA:9203-9209): the
		// parameter is made whatever it is, and what is reported of it is CheckDefinitionQualifier's and, of its names,
		// DefinitionUseValidationQuery's
		if (bReportAttributes && (OutElement.Identifier->HasAttributes() || ParamAst.HasAttributes()))
		{
			// The first attribute of the definition, else of the name. The parameter is made all the same, and nothing reads
			// its attributes. Of a parameter of a parameter that is a function nothing is reported.
			const VerseInc::CExpressionBase& AttributeExpr = ParamAst.HasAttributes() ? *ParamAst._Attributes[0]._Expression : *OutElement.Identifier->_Attributes[0]._Expression;
			ReportGlitch(Scope, AttributeExpr, VerseLegacy::EDiagnostic::ErrSemantic_InvalidAttributeScope, "Attributes are not allowed on parameters.");
		}
		return true;
	}

	// As CreateExplicitParamDataDefinition. bFunction: the parameter is the function's, not one of a parameter that is a function.
	// False if not handled.
	bool CreateExplicitParamDataDefinition(const VerseInc::CExprDefinition& ParamAst, bool bFunction, FParamDefinitions& Params)
	{
		++Params.ExplicitIndex;

		FFunctionParam Param;
		if (!ParamAst.Element())
		{
			if (Params.FirstNamedIndex != INDEX_NONE)
			{
				ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_NamedMustFollowNamed,
					uLang::CUTF8String("Parameter #%d must be named. Once an earlier parameter is named (prefixed with `?`) any parameters that follow must also be named.", Params.ExplicitIndex));
				Params.FirstNamedIndex = INDEX_NONE;
			}
			if (bFunction)
			{
				Param.Name = GenerateUnnamedParamName();
			}
		}
		else
		{
			// TODO: what a parameter that is not handled here reports of what follows
			FParamElement Element;
			if (!AnalyzeParamElement(ParamAst, Element, bFunction))
			{
				if (!Element.bMalformed)
				{
					return false;
				}

				// As LSA:9102-9119: the function has a parameter with a generated name all the same
				ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_MalformedParameter,
					uLang::CUTF8String("Parameter #%d is malformed - expected `[?]ParamName:type[= DefaultExpr]`.", Params.ExplicitIndex));
				if (ParamAst.Value() || ParamAst.IsNamed())
				{
					// TODO: the default of a parameter that names nothing, and one that is named
					Params.bError = true;
					return true;
				}
				if (bFunction)
				{
					Param.Name = GenerateUnnamedParamName();
					Result.Params.Add(MoveTemp(Param));
				}
				return true;
			}

			const uLang::CUTF8String ErrorDesc(Element.Identifier->_Symbol.GetText());
			if (ParamAst.IsNamed())
			{
				if (Params.FirstNamedIndex == INDEX_NONE)
				{
					Params.FirstNamedIndex = Params.ExplicitIndex - 1;
				}
			}
			else if (Params.FirstNamedIndex != INDEX_NONE)
			{
				ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_NamedMustFollowNamed,
					uLang::CUTF8String("Parameter #%d must be named `?%s`. Once an earlier parameter is named (prefixed with `?`) any parameters that follow must also be named.", Params.ExplicitIndex,
						ErrorDesc.AsCString()));
				Params.FirstNamedIndex = INDEX_NONE;
			}

			if (ParamAst.Value() && !ParamAst.IsNamed())
			{
				// It is then taken as named
				ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_DefaultMustBeNamed,
					uLang::CUTF8String("Parameter #%d should be `?%s` with a prefixed question mark indicating it matches with a named argument when specifying a value other than the default.",
						Params.ExplicitIndex, ErrorDesc.AsCString()));
			}

			FParamDefinitions InvocationParams;
			if (Element.Invocation != nullptr && !AddParamDefinitionsFromExpression(*Element.Invocation->GetArgument(), false, InvocationParams))
			{
				return false;
			}
			Params.bError |= InvocationParams.bError;
			Params.bSkipped |= InvocationParams.bSkipped;

			// The name's glitches are those of DefinitionNameQuery and DefinitionConflictsQuery. A second definition of the name
			// changes no type here: a use of the name is what is not handled (AnalyzeTypeIdentifier).
			Param.Name = uLang::CUTF8String(Element.Identifier->_Symbol.GetText());
			Param.bNamed = ParamAst.IsNamed() || ParamAst.Value();
			Param.Node = MakeAstNodeRef(Scope.Root, ParamAst);
		}

		if (bFunction)
		{
			Result.Params.Add(MoveTemp(Param));
		}
		return true;
	}

	// As AddImplicitParamTypeVariableFromExpression and CreateImplicitParamTypeVariable. False if not handled.
	bool CreateImplicitParamTypeVariable(const VerseInc::CExpressionBase& ParamAst, FParamDefinitions& Params)
	{
		if (ParamAst.GetNodeType() != VerseInc::EAstNodeType::Definition)
		{
			// The function has no type variable of it, and no parameter has a place of it (LSA:9015-9030)
			ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_MalformedImplicitParameter, "Implicit parameter is malformed.");
			return true;
		}

		const VerseInc::CExprDefinition& Definition = static_cast<const VerseInc::CExprDefinition&>(ParamAst);
		if (Definition.Value() || !Definition.ValueDomain())
		{
			// TODO: ErrSemantic_DefaultMustBeNamed for a default; ErrSemantic_MalformedImplicitParameter for no type
			return false;
		}

		// One with no name, or with a left side that names no definition, has a generated name, which no source names: the
		// function's scope has no definition of it
		FParamElement Element;
		uLang::CUTF8String Name;
		FFunctionTypeVariable TypeVariable;
		if (!Definition.Element())
		{
			Name = GenerateUnnamedParamName();
		}
		else if (!AnalyzeParamElement(Definition, Element, true))
		{
			if (!Element.bMalformed)
			{
				// TODO: ErrSemantic_Unsupported for a mutable or live one
				return false;
			}
			ReportGlitch(Scope, Definition, VerseLegacy::EDiagnostic::ErrSemantic_MalformedParameter, "Parameter is malformed - expected `ParamName:type`.");
			Name = GenerateUnnamedParamName();
		}
		else
		{
			if (Element.Invocation != nullptr)
			{
				if (Element.Invocation->HasAttributes())
				{
					// TODO: the attributes of one that is a function (DeferredValidateAndPropagateAttributes)
					return false;
				}
				ReportGlitch(Scope, *Element.Invocation, VerseLegacy::EDiagnostic::ErrSemantic_Unsupported, "Function implicit parameters are unsupported.");
			}

			// A second definition of the name is a variable of its own. The glitch of the two is DefinitionConflictsQuery's.
			Name = uLang::CUTF8String(Element.Identifier->_Symbol.GetText());
			TypeVariable.Definition = FindDefinition(MakeAstNodeRef(Scope.Root, Definition));
			check(!TypeVariable.Definition.Identity.IsZero());
		}

		// As CreateFlowTypes: nothing has flowed into either bound. The handle is filled in when the bounds are known.
		const TOutputHandle<FTypeVariableType> Output = CreateTypeVariableHandle(Name);
		TypeVariable.Name = Name;
		TypeVariable.Variable = Output;
		TypeVariable.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Any);
		TypeVariable.PositiveType = Context.Execute(GlobalTypeQuery, ETypeKind::False);
		State.TypeVariables.Add(MoveTemp(TypeVariable));
		ImplicitParamOutputs.Add(Output);
		return true;
	}

	// As AddParamDefinitionsFromExpression: the definitions of the parameters, before any has a type. False if not handled.
	bool AddParamDefinitionsFromExpression(const VerseInc::CExpressionBase& ParamAst, bool bFunction, FParamDefinitions& Params)
	{
		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
		{
			if (Params.FirstNamedIndex != INDEX_NONE)
			{
				// A tuple parameter is positional, and its elements are parameters of this list
				ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_NamedMustFollowNamed,
					"A tuple parameter can't follow a named parameter. Once an earlier parameter is named (prefixed with `?`) any parameters that follow must also be named.");
				Params.FirstNamedIndex = INDEX_NONE;
			}
			for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(ParamAst).GetSubExprs())
			{
				if (!AddParamDefinitionsFromExpression(*SubExpr, bFunction, Params))
				{
					return false;
				}
			}
			return true;
		}
		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Definition)
		{
			return CreateExplicitParamDataDefinition(static_cast<const VerseInc::CExprDefinition&>(ParamAst), bFunction, Params);
		}
		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Definition_Where && bFunction)
		{
			const VerseInc::CExprWhere& Where = static_cast<const VerseInc::CExprWhere&>(ParamAst);
			if (!AddParamDefinitionsFromExpression(*Where.Lhs(), bFunction, Params))
			{
				return false;
			}
			for (const uLang::TSPtr<VerseInc::CExpressionBase>& Rhs : Where.Rhs())
			{
				if (!CreateImplicitParamTypeVariable(*Rhs, Params))
				{
					return false;
				}
			}
			return true;
		}

		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Definition_Where)
		{
			// A `where` in a parameter that is a function: what is on its left, and no type variable
			if (!AddParamDefinitionsFromExpression(*static_cast<const VerseInc::CExprWhere&>(ParamAst).Lhs(), bFunction, Params))
			{
				return false;
			}
			ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Higher-rank types aren't yet implemented");

			// TODO: the parameters the function has all the same
			Params.bError = true;
			return true;
		}

		// The function has no parameter of it (LSA:9256-9261)
		ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_MalformedParameter, "Parameter is malformed.");
		Params.bSkipped = true;
		return true;
	}

	// The types an expression in type position in the function's scope denotes. False if not handled.
	bool AnalyzeType(const VerseInc::CExpressionBase& TypeAst, FParamType& OutType)
	{
		FTypeExpression TypeExpression;
		AnalyzeTypeTypes(Context, Project, GetTypeScope(), TypeAst, TypeExpression);
		if (TypeExpression.Kind != ETypeExpressionKind::IsType)
		{
			// Not handled
			return false;
		}
		OutType.NegativeType = TypeExpression.NegativeType;
		OutType.PositiveType = TypeExpression.PositiveType;
		return true;
	}

	// Whether TypeAst is a call whose argument is a function, which is taken as a type there: `subtype(F)`. Nothing is reported.
	bool IsCallWithFunction(const VerseInc::CExpressionBase& TypeAst)
	{
		if (TypeAst.GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
		{
			return false;
		}
		FTypeExpressionScope ArgumentScope = GetTypeScope();
		ArgumentScope.Glitches = nullptr;
		ArgumentScope.UseChecks = nullptr;
		ArgumentScope.Values = nullptr;
		ArgumentScope.MapKeys = nullptr;
		ArgumentScope.Operands = nullptr;
		FTypeExpression Argument;
		AnalyzeTypeExpression(Context, Project, ArgumentScope, *static_cast<const VerseInc::CExprInvocation&>(TypeAst).GetArgument(), Argument);
		return Argument.Kind == ETypeExpressionKind::IsFunction;
	}

	// Whether a type that Type is written with is made of Variable: `?t`, `[]t`, a tuple or a function type with `t`, also
	// through the bounds of the type variables that have theirs. Variable as a bound itself is not: `t:subtype(u), u:subtype(t)`
	// has two variables of one type. The arguments of a class or of a union are not followed: a definition stands between.
	bool IsMadeOfTypeVariable(const TQueryHandle<FType>& Variable, const TQueryHandle<FType>& Type, bool bInType, TArray<TPair<TQueryHandle<FType>, bool>>& Visited)
	{
		TQueryHandle<FType> Normal = Type;
		for (;;)
		{
			if (Normal.Identity.IsZero())
			{
				return false;
			}
			if (Normal == Variable)
			{
				return bInType;
			}
			if (FindUnknownBound(&State, Normal) != nullptr)
			{
				// Its own type is held against it when its bounds are known
				return false;
			}
			const FAliasType* Alias = Normal.Get()->As<FAliasType>();
			if (Alias == nullptr)
			{
				break;
			}
			Normal = Alias->AliasedType;
		}

		const auto Is = [this, &Variable, &Visited](const TQueryHandle<FType>& Part) { return IsMadeOfTypeVariable(Variable, Part, true, Visited); };
		const FType& NormalType = *Normal.Get();
		switch (NormalType.Kind)
		{
		case ETypeKind::Variable:
			if (Visited.Contains(TPair<TQueryHandle<FType>, bool>(Normal, bInType)))
			{
				return false;
			}
			Visited.Emplace(Normal, bInType);
			return IsBoundMadeOfTypeVariable(Variable, NormalType.As<FTypeVariableType>()->NegativeType, bInType, Visited)
				|| IsBoundMadeOfTypeVariable(Variable, NormalType.As<FTypeVariableType>()->PositiveType, bInType, Visited);
		case ETypeKind::Array:
			return Is(NormalType.As<FArrayType>()->InnerType);
		case ETypeKind::Generator:
			return Is(NormalType.As<FGeneratorType>()->InnerType);
		case ETypeKind::Map:
			return Is(NormalType.As<FMapType>()->KeyType) || Is(NormalType.As<FMapType>()->ValueType);
		case ETypeKind::Option:
			return Is(NormalType.As<FOptionType>()->ValueType);
		case ETypeKind::Tuple:
			return NormalType.As<FTupleType>()->Elements.ContainsByPredicate(Is);
		case ETypeKind::Named:
			return Is(NormalType.As<FNamedType>()->ValueType);
		case ETypeKind::TypeType:
			return Is(NormalType.As<FTypeType>()->NegativeType) || Is(NormalType.As<FTypeType>()->PositiveType);
		case ETypeKind::Pointer:
			return Is(NormalType.As<FPointerType>()->NegativeValueType) || Is(NormalType.As<FPointerType>()->PositiveValueType);
		case ETypeKind::Reference:
			return Is(NormalType.As<FReferenceType>()->NegativeValueType) || Is(NormalType.As<FReferenceType>()->PositiveValueType);
		case ETypeKind::Function:
			return Is(NormalType.As<FFunctionType>()->ParamsType) || Is(NormalType.As<FFunctionType>()->ReturnType);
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
		case ETypeKind::Class:
		case ETypeKind::Module:
		case ETypeKind::Enumeration:
		case ETypeKind::Union:
		case ETypeKind::Persistable:
		case ETypeKind::Object:
		case ETypeKind::Alias:
		case ETypeKind::Slot:
		default:
			return false;
		}
	}

	// As IsMadeOfTypeVariable of the two types of Bound, the type of types a variable is bounded by
	bool IsBoundMadeOfTypeVariable(const TQueryHandle<FType>& Variable, const TQueryHandle<FType>& Bound, bool bInType, TArray<TPair<TQueryHandle<FType>, bool>>& Visited)
	{
		const FTypeType* TypeType = AsTypeType(&State, Bound);
		if (TypeType == nullptr)
		{
			return IsMadeOfTypeVariable(Variable, Bound, bInType, Visited);
		}
		return IsMadeOfTypeVariable(Variable, TypeType->NegativeType, bInType, Visited) || IsMadeOfTypeVariable(Variable, TypeType->PositiveType, bInType, Visited);
	}

	// As AnalyzeImplicitParam: the bounds of the next type variable of a `where`. False if not handled.
	bool AnalyzeImplicitParam(const VerseInc::CExprDefinition& ParamAst)
	{
		const int32 ParamOffset = ImplicitIndex++;

		FParamType ParamType;
		if (!AnalyzeType(*ParamAst.ValueDomain(), ParamType))
		{
			return false;
		}
		if (IsCallWithFunction(*ParamAst.ValueDomain()))
		{
			// TODO: the bound of a function taken as a type, the type of its parameters and the type of its result: the
			// second Constrain does not hold of the two, and nothing flows into the positive bound (LSA:9320-9329)
			return false;
		}
		const auto IsTypeOrUnknown = [this](const TQueryHandle<FType>& Type)
		{
			return AsTypeType(&State, Type) != nullptr || (FindUnknownBound(&State, Type) == nullptr && GetNormalType(Type).Get()->Kind == ETypeKind::Unknown);
		};
		if (!IsTypeOrUnknown(ParamType.NegativeType) || !IsTypeOrUnknown(ParamType.PositiveType))
		{
			// The variable is then of the unknown type, as one with an error in its type
			ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Implicit parameters of non-`type` and non-`subtype` type aren't yet implemented.");
			ParamType.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
			ParamType.PositiveType = ParamType.NegativeType;
		}

		// As Constrain of the positive bound to the negative type, and of the positive type to the negative bound: each flows over
		// the flow edge into the other bound (MergeNegativeChild and MergePositiveChild in ConstrainImpl, which meet and join)
		FFunctionTypeVariable& TypeVariable = State.TypeVariables[ParamOffset];
		FTypeVariableType Variable;
		Variable.Name = TypeVariable.Name;
		const uint32 UploadedAtFNVersion = GetUploadedAtFNVersion(*State.Scope.Get());
		FTypeRelationContext MeetRelation{Context, Project, UploadedAtFNVersion, &State};
		FTypeRelationContext JoinRelation{Context, Project, UploadedAtFNVersion, &State};
		Variable.NegativeType = Meet(MeetRelation, TypeVariable.NegativeType, ParamType.NegativeType);
		Variable.PositiveType = Join(JoinRelation, TypeVariable.PositiveType, ParamType.PositiveType);
		if (Variable.NegativeType.Identity.IsZero() || Variable.PositiveType.Identity.IsZero())
		{
			// TODO: what Meet and Join do not handle
			return false;
		}
		DropAliasOfRequiredType(TypeVariable, Variable);

		// The legacy compiler has no test of this: what walks the parts of such a variable's type there never ends
		TArray<TPair<TQueryHandle<FType>, bool>> Visited;
		const TQueryHandle<FType> VariableType = TypeVariable.Variable;
		if (IsBoundMadeOfTypeVariable(VariableType, Variable.NegativeType, false, Visited) || IsBoundMadeOfTypeVariable(VariableType, Variable.PositiveType, false, Visited))
		{
			ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, uLang::CUTF8String("The type of type variable `%s` depends on itself.", TypeVariable.Name.AsCString()));
			return false;
		}

		if (Scope.UseChecks != nullptr && Scope.UseChecks->Glitches != nullptr)
		{
			RequireImplicitParamUses(ParamAst, TypeVariable, ParamType);
		}

		// The bounds are known from here (TypeVariableBound)
		ImplicitParamOutputs[ParamOffset].Finalize(MoveTemp(Variable));
		TypeVariable.NegativeType = TQueryHandle<FType>();
		TypeVariable.PositiveType = TQueryHandle<FType>();
		return true;
	}

	// What the parameters the variable was an argument of before require of it has flowed into the negative bound by then.
	// The meet of the two is the type as written where the code is valid, but that of two types of one normal type, which
	// is the first: the bound of the parameter, with no alias (MeetImpl). No super type is read for it.
	// TODO: of parameters with different bounds, the one the type as written is an alias of where it is not the first
	void DropAliasOfRequiredType(const FFunctionTypeVariable& TypeVariable, FTypeVariableType& Variable)
	{
		const FTypeType* RequiredType = TypeVariable.RequiredType.Identity.IsZero() ? nullptr : GetNormalType(TypeVariable.RequiredType).Get()->As<FTypeType>();
		const FTypeType* WrittenType = GetNormalType(Variable.NegativeType).Get()->As<FTypeType>();
		if (RequiredType == nullptr || WrittenType == nullptr || FindUnknownBound(&State, WrittenType->NegativeType) != nullptr || FindUnknownBound(&State, WrittenType->PositiveType) != nullptr)
		{
			return;
		}
		const TQueryHandle<FType> RequiredNegativeType = GetNormalType(RequiredType->NegativeType);
		const TQueryHandle<FType> RequiredPositiveType = GetNormalType(RequiredType->PositiveType);
		if (WrittenType->PositiveType != RequiredPositiveType && GetNormalType(WrittenType->PositiveType) == RequiredPositiveType && GetNormalType(WrittenType->NegativeType) == RequiredNegativeType)
		{
			Variable.NegativeType = Context.Execute(TypeTypeQuery, RequiredNegativeType, RequiredPositiveType, RequiredType->Constraints | WrittenType->Constraints);
		}
	}

	// As the second Constrain of AnalyzeImplicitParam (LSA:9320-9329): the type the variable is given against what the
	// parameters it was an argument of before require of it, which has flowed into its negative bound with the negative type
	// by then. Nothing flows into the positive bound here, so the first Constrain holds. Made where the names are checked: it
	// reads the super types of classes, which no type waits for.
	void RequireImplicitParamUses(const VerseInc::CExprDefinition& ParamAst, const FFunctionTypeVariable& TypeVariable, const FParamType& ParamType)
	{
		if (TypeVariable.RequiredType.Identity.IsZero())
		{
			return;
		}
		const uint32 UploadedAtFNVersion = GetUploadedAtFNVersion(*State.Scope.Get());
		FTypeRelationContext MeetRelation{Context, Project, UploadedAtFNVersion, &State};
		const TQueryHandle<FType> NegativeBound = Meet(MeetRelation, TypeVariable.RequiredType, ParamType.NegativeType);
		if (NegativeBound.Identity.IsZero())
		{
			// TODO: what Meet does not handle
			return;
		}
		FTypeRelationContext Relation{Context, Project, UploadedAtFNVersion, &State};
		if (Constrain(Relation, ParamType.PositiveType, NegativeBound) != ESubtype::No || IsCodeNotHandled(Context, NegativeBound) || IsCodeNotHandled(Context, ParamType.PositiveType)
			|| ParamAst.GetMappedVstNode().Member.IsNullOrEmpty())
		{
			return;
		}
		ReportGlitch(*Scope.UseChecks->Glitches, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_IncompatibleArgument,
			uLang::CUTF8String("Implicit type parameter use requires type %s, but is known to only be %s.", AsCode(Context, *NegativeBound.Get()).AsCString(), AsCode(Context, *ParamType.PositiveType.Get()).AsCString()));
	}

	// Fills in the type variables of a `where` whose type was not reached, so that no handle is left with no content
	void FinalizeImplicitParams()
	{
		for (int32 ParamOffset = 0; ParamOffset < ImplicitParamOutputs.Num(); ++ParamOffset)
		{
			FFunctionTypeVariable& TypeVariable = State.TypeVariables[ParamOffset];
			if (!TypeVariable.NegativeType.Identity.IsZero())
			{
				FTypeVariableType Variable;
				Variable.Name = TypeVariable.Name;
				Variable.NegativeType = TypeVariable.NegativeType;
				Variable.PositiveType = TypeVariable.PositiveType;
				ImplicitParamOutputs[ParamOffset].Finalize(MoveTemp(Variable));
				TypeVariable.NegativeType = TQueryHandle<FType>();
				TypeVariable.PositiveType = TQueryHandle<FType>();
			}
		}
	}

	// As AnalyzeParam of a CExprMakeTuple. False if not handled.
	bool AnalyzeParamTuple(TConstArrayView<const VerseInc::CExpressionBase*> SubExprs, bool bFunction, FParamType& OutType)
	{
		FTypeList NegativeElementTypes;
		FTypeList PositiveElementTypes;
		int32 FirstNamedIndex = SubExprs.Num();
		for (int32 SubExprIndex = 0; SubExprIndex < SubExprs.Num(); ++SubExprIndex)
		{
			FParamType ElementType;
			if (!AnalyzeParamExpression(*SubExprs[SubExprIndex], bFunction, ElementType))
			{
				return false;
			}
			NegativeElementTypes.Types.Add(ElementType.NegativeType);
			PositiveElementTypes.Types.Add(ElementType.PositiveType);

			const bool bNamed = FindUnknownBound(&State, ElementType.PositiveType) == nullptr && ElementType.PositiveType.Get()->Kind == ETypeKind::Named;
			if (bNamed)
			{
				if (FirstNamedIndex == SubExprs.Num())
				{
					FirstNamedIndex = SubExprIndex;
				}
			}
			else
			{
				// A parameter with no name after a named one, which is an error: those before it are positional
				FirstNamedIndex = SubExprs.Num();
			}
		}
		OutType.NegativeType = Context.Execute(TupleTypeQuery, MoveTemp(NegativeElementTypes), FirstNamedIndex);
		OutType.PositiveType = Context.Execute(TupleTypeQuery, MoveTemp(PositiveElementTypes), FirstNamedIndex);
		return true;
	}

	// As AnalyzeParam of a CExprWhere: the parameters, then the type of each type variable. False if not handled.
	bool AnalyzeParamWhere(const VerseInc::CExprWhere& ParamAst, FParamType& OutType)
	{
		if (!AnalyzeParamExpression(*ParamAst.Lhs(), true, OutType))
		{
			return false;
		}
		for (const uLang::TSPtr<VerseInc::CExpressionBase>& ImplicitParam : ParamAst.Rhs())
		{
			// As AnalyzeImplicitParamExpression: what is no definition made no type variable
			if (ImplicitParam->GetNodeType() == VerseInc::EAstNodeType::Definition && !AnalyzeImplicitParam(static_cast<const VerseInc::CExprDefinition&>(*ImplicitParam)))
			{
				return false;
			}
		}
		return true;
	}

	// The type variables `t` and `u` of an explicit type parameter `t:type`, whose type is then `type(u, u)` (AnalyzeParam).
	// False if not handled.
	bool CreateExplicitTypeVariables(int32 ParamIndex, FParamType& ParamType)
	{
		const uLang::CUTF8String TypeVariableName = Result.Params[ParamIndex].Name;
		if (Context.Execute(ScopeDefinitionsQuery, State.Scope, TypeVariableName, FQualifier(), State.Scope.Get()->Package).Get()->Definitions.Num() > 1)
		{
			// TODO: the legacy compiler makes a second definition of the name. Two type variables of one name would be two
			// handles with one key here. The glitch of the two is DefinitionConflictsQuery's.
			return false;
		}

		// Each variable names the other, so both have a handle before either is filled in
		const uLang::CUTF8String NegativeTypeVariableName = GenerateUnnamedParamName();
		const TOutputHandle<FTypeVariableType> TypeVariableOutput = CreateTypeVariableHandle(TypeVariableName);
		const TOutputHandle<FTypeVariableType> NegativeTypeVariableOutput = CreateTypeVariableHandle(NegativeTypeVariableName);
		const TQueryHandle<FTypeVariableType> TypeVariable = TypeVariableOutput;
		const TQueryHandle<FTypeVariableType> NegativeTypeVariable = NegativeTypeVariableOutput;
		const TQueryHandle<FType> TypeVariableType = TypeVariable;
		const TQueryHandle<FType> NegativeTypeVariableType = NegativeTypeVariable;

		const TQueryHandle<FType> NegativeNormalType = GetNormalType(ParamType.NegativeType);
		const TQueryHandle<FType> PositiveNormalType = GetNormalType(ParamType.PositiveType);
		const FTypeType TypeVariableNegativeType = *NegativeNormalType.Get()->As<FTypeType>();
		const FTypeType TypeVariablePositiveType = *PositiveNormalType.Get()->As<FTypeType>();

		FTypeVariableType Variable;
		Variable.Name = TypeVariableName;
		Variable.NegativeType = NegativeNormalType;
		Variable.PositiveType = PositiveNormalType;
		Variable.ExplicitParamVariable = TypeVariable;
		Variable.NegativeTypeVariable = NegativeTypeVariable;
		TypeVariableOutput.Finalize(MoveTemp(Variable));

		// `u` is bounded below by the original lower bound, above by `t`
		FTypeVariableType NegativeVariable;
		NegativeVariable.Name = NegativeTypeVariableName;
		NegativeVariable.NegativeType = Context.Execute(TypeTypeQuery, TypeVariablePositiveType.NegativeType, TypeVariableType, Verse::ETypeConstraintFlags::None);
		NegativeVariable.PositiveType = Context.Execute(TypeTypeQuery, TypeVariableNegativeType.NegativeType, TypeVariableType, Verse::ETypeConstraintFlags::None);
		NegativeVariable.ExplicitParamVariable = TypeVariable;
		NegativeTypeVariableOutput.Finalize(MoveTemp(NegativeVariable));

		// The parameter gets a new name: `t` is now the type variable's (SetName, LSA:9410). The parameter's definition in the
		// function's scope is from here the type variable. It has no name of the parameter's own to be found by.
		const TQueryHandle<FDefinition> Definition = Result.Params[ParamIndex].Node.Member.Identity.IsZero() ? TQueryHandle<FDefinition>() : FindDefinition(Result.Params[ParamIndex].Node);
		State.TypeVariables.Add(FFunctionTypeVariable{Definition, TypeVariableName, TypeVariable});
		State.TypeVariables.Add(FFunctionTypeVariable{TQueryHandle<FDefinition>(), NegativeTypeVariableName, NegativeTypeVariable});
		Result.Params[ParamIndex].Name = GenerateUnnamedParamName();
		Result.Params[ParamIndex].ImplicitParam = TypeVariable;

		ParamType.NegativeType = Context.Execute(TypeTypeQuery, NegativeTypeVariableType, NegativeTypeVariableType, TypeVariablePositiveType.Constraints);
		ParamType.PositiveType = ParamType.NegativeType;
		return true;
	}

	// As AnalyzeParam of a CExprDefinition. False if not handled.
	bool AnalyzeParam(const VerseInc::CExprDefinition& ParamAst, bool bFunction, FParamType& OutType)
	{
		const int32 ParamIndex = bFunction ? ExplicitIndex++ : INDEX_NONE;

		if (!ParamAst.ValueDomain())
		{
			// The parameter is then of the unknown type
			ReportGlitch(Scope, ParamAst, VerseLegacy::EDiagnostic::ErrSemantic_MalformedParameter, "Parameter missing type.");
			OutType.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
			OutType.PositiveType = OutType.NegativeType;
		}
		else if (!AnalyzeType(*ParamAst.ValueDomain(), OutType))
		{
			return false;
		}

		FParamElement Element;
		if (ParamAst.Element() && !AnalyzeParamElement(ParamAst, Element))
		{
			if (!Element.bMalformed)
			{
				return false;
			}

			// A left side that names no definition: the parameter is of the types of its value domain (LSA:9102-9119)
			Element = FParamElement();
		}

		if (Element.Invocation != nullptr)
		{
			// A parameter that is a function: what it is declared to be is what the function returns
			FParamType ParamsType;
			if (!AnalyzeParamExpression(*Element.Invocation->GetArgument(), false, ParamsType))
			{
				return false;
			}
			const FEffectSet ParamFunctionEffects = GetEffectsFromAttributes(*Scope.Scope.Get(), *Element.Invocation, Table, Table.EffectSets.FunctionDefault, Scope.Glitches);
			OutType.NegativeType = Context.Execute(FunctionTypeQuery, ParamsType.PositiveType, OutType.NegativeType, ParamFunctionEffects, FTypeVariableList(), false, false);
			OutType.PositiveType = Context.Execute(FunctionTypeQuery, ParamsType.NegativeType, OutType.PositiveType, ParamFunctionEffects, FTypeVariableList(), false, false);
		}

		if (ParamIndex != INDEX_NONE)
		{
			// As the test of AnalyzeParam (LSA:9351-9357): a parameter whose type is a type of types is an explicit type parameter.
			// Its syntax does not say so: `t:type`, `t:subtype(c)`, and `t:a` where `a` is an alias of either.
			if (AsTypeType(&State, OutType.NegativeType) != nullptr && AsTypeType(&State, OutType.PositiveType) != nullptr)
			{
				if (!CreateExplicitTypeVariables(ParamIndex, OutType))
				{
					return false;
				}
			}
			else
			{
				if (!Result.Params[ParamIndex].Node.Member.Identity.IsZero())
				{
					// From here the parameter's definition has a type, and is data
					const TQueryHandle<FDefinition> Definition = FindDefinition(Result.Params[ParamIndex].Node);
					if (!Definition.Identity.IsZero())
					{
						State.DataParams.Add(Definition);
						State.DataParamTypes.Add(OutType.PositiveType);
					}
				}
				if (bParametricType && ParamAst.ValueDomain())
				{
					// AnalyzeInvokeType relies on this rule to recognize type arguments given to a type that is not parametric (LSA:9546-9555)
					ReportGlitch(Scope, *ParamAst.ValueDomain(), VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented,
						"Parameters of a function without a specified return type must be of type `type`.");
				}
			}

			Result.Params[ParamIndex].NegativeType = OutType.NegativeType;
			Result.Params[ParamIndex].PositiveType = OutType.PositiveType;
		}

		// The default value is CheckParameterDefaults's (the Deferred_NonFunctionExpressions task of AnalyzeParam), which
		// has the types of a parameter of the function from its parameter, and of any other from here
		if (ParamIndex == INDEX_NONE && ParamAst.Value())
		{
			const SAstNodeRef DefaultNode = MakeAstNodeRef(Scope.Root, ParamAst);
			if (!Result.InnerDefaults.ContainsByPredicate([&DefaultNode](const FInnerParamDefault& Default) { return Default.Node.Id.Hash == DefaultNode.Id.Hash; }))
			{
				Result.InnerDefaults.Add(FInnerParamDefault{DefaultNode, OutType.NegativeType, OutType.PositiveType});
			}
		}

		// A default with no `?` is taken as named by the parameter's name (CreateExplicitParamDataDefinition)
		if (ParamAst.IsNamed() || (ParamAst.Value() && Element.Identifier != nullptr))
		{
			const uLang::CUTF8String Name(ParamAst.IsNamed() ? ParamAst.GetName().GetText() : Element.Identifier->_Symbol.GetText());
			const bool bHasValue = ParamAst.Value();
			OutType.NegativeType = Context.Execute(NamedTypeQuery, Name, OutType.NegativeType, bHasValue);
			OutType.PositiveType = Context.Execute(NamedTypeQuery, Name, OutType.PositiveType, bHasValue);
		}
		return true;
	}

	// As AnalyzeParamExpression: the type of the parameters an expression is. False if not handled.
	bool AnalyzeParamExpression(const VerseInc::CExpressionBase& ParamAst, bool bFunction, FParamType& OutType)
	{
		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
		{
			TArray<const VerseInc::CExpressionBase*> SubExprs;
			for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(ParamAst).GetSubExprs())
			{
				SubExprs.Add(SubExpr.Get());
			}
			return AnalyzeParamTuple(SubExprs, bFunction, OutType);
		}
		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Definition)
		{
			return AnalyzeParam(static_cast<const VerseInc::CExprDefinition&>(ParamAst), bFunction, OutType);
		}
		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Definition_Where && bFunction)
		{
			return AnalyzeParamWhere(static_cast<const VerseInc::CExprWhere&>(ParamAst), OutType);
		}

		if (ParamAst.GetNodeType() == VerseInc::EAstNodeType::Definition_Where)
		{
			// TODO: a `where` in a parameter that is a function
			return false;
		}

		// What made no parameter is of the unknown type (LSA:9628-9629)
		OutType.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Unknown);
		OutType.PositiveType = OutType.NegativeType;
		return true;
	}

	// As TryAnalyzeDefinitionLhs and what AnalyzeFunctionDefinition does before its type task: the function, its effects and
	// the definitions of its parameters. False if not handled.
	bool AnalyzeFunctionDefinition()
	{
		// As CreateFunction (LSA:9737): the function is a scope in the one its definition is written in. Its definitions are
		// those AddParamDefinitionsFromExpression makes, which FunctionMembersQuery has.
		// A function written in a body is the definition the body made of it
		State.Enclosing = Scope.Function;
		State.Scope = !Declaration.IsNullOrEmpty() && IsLocal(*Declaration.Get())
			? TQueryHandle<FScope>(Context.Execute(ScopeQuery, MakeFunctionScopeKey(Declaration)))
			: GetFunctionScope(Context, MakeAstNodeRef(Scope.Root, DefinitionAst), Scope.Scope);
		State.Function = State.Scope.Get()->Function;
		Members = Context.Execute(FunctionMembersQuery, State.Function);

		State.bDefined = MakeFunctionDefinitions();
		return State.bDefined;
	}

	// As GetBuiltInAttributeHack of `constructor` on the function's name, which reports each after the first (LSA:8449-8471)
	void ReportRedundantConstructors()
	{
		bool bFound = false;
		for (const VerseInc::SAttribute& Attribute : IdentifierAst->_Attributes)
		{
			if (!IsAttributeHack(Attribute, Words.ConstructorClass))
			{
				continue;
			}
			if (bFound)
			{
				ReportGlitch(Scope, *Attribute._Expression, VerseLegacy::EDiagnostic::ErrSemantic_InvalidEffectDeclaration,
					uLang::CUTF8String("Redundant effect attribute <%s>", Words.ConstructorClass.AsCString()));
			}
			bFound = true;
		}
	}

	bool MakeFunctionDefinitions()
	{
		if (GetScopeLookupKind(Scope.Scope) != EIdentifierLookupKind::Scope)
		{
			// TODO: a function where no name is looked up yet (LookupName): in a scope that a `using` that is not handled
			// adds to
			return false;
		}

		const VerseInc::CExpressionBase* Element = DefinitionAst.Element().Get();
		if (Element != nullptr && Element->GetNodeType() == VerseInc::EAstNodeType::Definition_Var)
		{
			const VerseInc::CExpressionBase* Operand = static_cast<const VerseInc::CExprVar&>(*Element).Operand().Get();
			if (Operand->GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation
				&& static_cast<const VerseInc::CExprInvocation&>(*Operand).GetCallee()->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
			{
				// As AnalyzeFunctionDefinition (LSA:9794-9800), which goes on with the function as with any other
				ReportGlitch(Scope, DefinitionAst, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Function mutable variables with `var F()` syntax are not yet implemented.");
				if (DefinitionAst.ValueDomain() && !static_cast<const VerseInc::CExprVar&>(*Element)._bIsLive)
				{
					Element = Operand;
				}
			}
		}
		if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
		{
			// TODO: the function `var F()` with no return type defines all the same, and a live function
			return false;
		}
		InvocationAst = static_cast<const VerseInc::CExprInvocation*>(Element);
		if (!InvocationAst->GetCallee() || InvocationAst->GetCallee()->GetNodeType() != VerseInc::EAstNodeType::Identifier_Unresolved)
		{
			// TODO: a callee that is no identifier (TryAnalyzeDefinitionLhs)
			return false;
		}
		IdentifierAst = static_cast<const VerseInc::CExprIdentifierUnresolved*>(InvocationAst->GetCallee().Get());

		// `(Lhs).Name(Rhs)` is `operator'.Name'(Lhs, (Rhs))`
		if (IdentifierAst->Context())
		{
			const VerseInc::CExpressionBase* ContextCore = IdentifierAst->Context().Get();
			while (ContextCore->GetNodeType() == VerseInc::EAstNodeType::Definition_Where)
			{
				ContextCore = static_cast<const VerseInc::CExprWhere*>(ContextCore)->Lhs().Get();
			}
			if (ContextCore->GetNodeType() == VerseInc::EAstNodeType::Definition)
			{
				ExtensionParams.Add(IdentifierAst->Context().Get());
				ExtensionParams.Add(InvocationAst->GetArgument().Get());
				Result.ExtensionFieldAccessorKind = EExtensionFieldAccessorKind::ExtensionMethod;
			}
			else if (ContextCore != IdentifierAst->Context().Get() || ContextCore->GetNodeType() != VerseInc::EAstNodeType::Invoke_MakeTuple)
			{
				// TODO: a tuple under a `where`, and a context that is no definition
				return false;
			}
			// A context that is a tuple is reported as the form of the left side (DefinitionQuery): the function is no
			// extension method and has no parameter of the context (LSA:22971-22980)
		}
		// A function of square brackets, which are reported as the form of its left side (DefinitionQuery), is analyzed as
		// any other

		// A qualifier of the function's name is kept on the definition and no lookup reads it. Its checks are
		// CheckDefinitionQualifier's (AnalyzeDefinitionQualifier, LSA:21031-21041).

		// As AnalyzeFunctionDefinition (LSA:9815-9845): the effects, before anything else of the function is analyzed
		ReportRedundantConstructors();
		const FFunctionDefinitionEffects DefinitionEffects = GetFunctionDefinitionEffects(Context, *Scope.Scope.Get(), Table, DefinitionAst, *InvocationAst, Scope.Glitches);
		bMarkedAsConstructor = DefinitionEffects.bMarkedAsConstructor;
		bParametricType = DefinitionEffects.bParametricType;
		Effects = DefinitionEffects.Effects;
		if (bParametricType && VerseLegacy::VerseFN::UploadedAtFNVersion::DisableParametricTypeEffectSpecifiers(GetUploadedAtFNVersion(*Scope.Scope.Get())) && Effects != DefinitionEffects.DefaultEffects)
		{
			ReportGlitch(Scope, DefinitionAst, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Functions representing parametric types may not have any effect other than `converges`.");
		}

		// As the Deferred_ValidateAttributes task of the effects (LSA:10266-10281), which reads the effects alone
		// TODO: ErrSemantic_AsyncRequiresTaskClass of a `suspends` function of a program with no `/Verse.org/Concurrency/task`
		// (GetTaskFunction)
		if (Effects[EVerseEffect::Suspends] && Effects[EVerseEffect::Decides])
		{
			// On the definee, as GetDefineeAst
			ReportGlitch(Scope, *DefinitionAst.Element(), VerseLegacy::EDiagnostic::ErrSemantic_MutuallyExclusiveEffects,
				"The suspends and decides effects are mutually exclusive and may not be used together.");
		}

		// TODO: what any other attribute on the parameters reports (DeferredValidateAndPropagateAttributes)
		bClosed = HasAttributeClassHack(*InvocationAst, Words.ClosedClass);

		// One list of parameters: of an extension method the two are the elements of one tuple
		FParamDefinitions Params;
		for (const VerseInc::CExpressionBase* ExtensionParam : ExtensionParams)
		{
			if (!AddParamDefinitionsFromExpression(*ExtensionParam, true, Params))
			{
				return false;
			}
		}
		if (ExtensionParams.Num() == 0 && !AddParamDefinitionsFromExpression(*InvocationAst->GetArgument(), true, Params))
		{
			return false;
		}
		if (Params.bError)
		{
			// TODO: what the types of the other parameters and the return type report (AnalyzeParam)
			return false;
		}
		if (Params.bSkipped && !DefinitionAst.ValueDomain())
		{
			// TODO: a function with no return type one of whose parameters is no definition: a call of it in a type is of
			// the unknown type, and its arguments are not analyzed
			return false;
		}

		// The names the function's scope defines
		TArray<uLang::CUTF8String> DefinedNames;
		for (const FFunctionMember& Member : Members.Get()->Members)
		{
			DefinedNames.AddUnique(Member.Name);
		}
		const uLang::CUTF8String FunctionName(IdentifierAst->_Symbol.GetText());
		DefinedNames.Remove(FunctionName);
		if (DefinesInInnerType(*InvocationAst->GetArgument(), Words.TypeMacro, DefinedNames) || (DefinitionAst.ValueDomain() && DefinesInInnerType(*DefinitionAst.ValueDomain(), Words.TypeMacro, DefinedNames))
			|| (IdentifierAst->Context() && DefinesInInnerType(*IdentifierAst->Context(), Words.TypeMacro, DefinedNames)))
		{
			// TODO: a `type{..}` in the function's scope that defines one of these names (RequireUnambiguousDefinition)
			return false;
		}

		// The function's own name: the `_` of `type{_():type{_():int}}` is ErrSemantic_AmbiguousDefinition if the two can take
		// the same arguments, which AreInnerFunctionsDistinct tells once the parameters have their types
		const TArray<uLang::CUTF8String> FunctionNames{FunctionName};
		if ((IdentifierAst->Context() && DefinesInInnerType(*IdentifierAst->Context(), Words.TypeMacro, FunctionNames))
			|| !CollectInnerFunctionsOfName(*InvocationAst->GetArgument(), Words.TypeMacro, FunctionName, InnerFunctionsOfName)
			|| (DefinitionAst.ValueDomain() && !CollectInnerFunctionsOfName(*DefinitionAst.ValueDomain(), Words.TypeMacro, FunctionName, InnerFunctionsOfName))
			|| (!InnerFunctionsOfName.IsEmpty() && Members.Get()->Members.ContainsByPredicate([&FunctionName](const FFunctionMember& Member) { return Member.Name == FunctionName; })))
		{
			// TODO: a `type{..}` that defines the function's name another way than as a function with no body that is in no
			// other `type{..}`, and one in a function with a parameter of the function's name
			return false;
		}
		return true;
	}

	// As RequireUnambiguousDefinition of each function of InnerFunctionsOfName, which the function's scope is around
	// (LSA:5028-5052, 10107): the two are overloads where no argument is of the parameter types of both. ParamType: of
	// this function. False if they are not, which is ErrSemantic_AmbiguousDefinition, or if not handled.
	bool AreInnerFunctionsDistinct(const FParamType& ParamType)
	{
		FTypeExpressionScope SilentScope = GetTypeScope();
		SilentScope.Glitches = nullptr;
		SilentScope.UseChecks = nullptr;
		SilentScope.Values = nullptr;
		SilentScope.MapKeys = nullptr;
		SilentScope.Operands = nullptr;
		SilentScope.BodyFunctionUses = nullptr;
		for (const VerseInc::CExprDefinition* InnerFunction : InnerFunctionsOfName)
		{
			FFunctionSignature InnerSignature;
			AnalyzeFunctionSignature(Context, Project, SilentScope, *InnerFunction, TQueryHandle<FDefinition>(), InnerSignature);
			if (InnerSignature.Kind != EFunctionSignatureKind::HasSignature || bClosed || InnerSignature.PositiveType.Get()->bClosed)
			{
				return false;
			}
			FTypeRelationContext Relation{Context, Project, GetUploadedAtFNVersion(*State.Scope.Get()), &State};
			if (AreDomainsDistinct(Relation, InnerSignature.PositiveType.Get()->ParamsType, ParamType.NegativeType) != ESubtype::Yes)
			{
				// TODO: ErrSemantic_AmbiguousDefinition of the function of the `type{..}`, and a relation that is not handled
				return false;
			}
		}
		return true;
	}

	// Whether a use of the function may be analyzed while its body is. The function is then not Generalized, so the use is of the
	// function itself and flows into its return types (Instantiate, StrongConnectFunctionVertex).
	// What the body's analysis runs is the body and, through RunDefinitionTask, the definitions that an identifier in what is run
	// means. So this follows every name of the body to every definition that has it in a module the name may mean a member
	// of (GetModulesInScope): no fewer than are run.
	// TODO: the functions the legacy compiler calls through CSemanticProgram, not by a name (_MapRemoveKey, _ComparableEqualOp)
	// TODO: one finder with the walk of the class of a parametric type in ProjectTypeDependenciesQuery (AddClassTypeNames)
	// bTypeBody: the body is a type expression. What it leads to names no member of a class then, and the task of a class,
	// struct or interface that is no parametric type analyzes its super types alone (EnqueueDeferredTypeTask, LSA:6237).
	// A union that is no parametric type has no task. Where this function has no type variable, the function of a class is
	// followed to its signature and its super types alone: a use of this function in a member of that class is of the one
	// function, in the ring of the class's body or not.
	bool MayBeUsedInBody(bool bTypeBody)
	{
		// A call of the name with an argument is no use of a function with no parameter: it is of another function of the
		// name, which the call chooses by the parameters alone (ResolveOverloads)
		const uLang::CUTF8String FunctionName(IdentifierAst->_Symbol.GetText());
		const bool bNoParameter = Result.Params.IsEmpty() && ExtensionParams.IsEmpty();
		if (CountIdentifiers(DefinitionAst, FunctionName) != 1 + (bNoParameter ? CountCallsWithArguments(DefinitionAst, FunctionName) : 0))
		{
			return true;
		}
		check(Declaration.Get()->Node.Get() == &DefinitionAst);
		return Context.Execute(FunctionUsedInBodyQuery, Project, Declaration, FunctionName, bTypeBody, bNoParameter, State.TypeVariables.Num() == 0).Get()->bMayBeUsed;
	}

	// As AnalyzeClass for the class that is the body of a function with no return type, or AnalyzeMacroCall_Union for the union
	// that is (LSA:7096-7122), and the function's return types. False if not handled.
	bool AnalyzeParametricType(bool bUnion, FParamType& OutReturnType)
	{
		// The class is named by the parameters as they are written, which the name of a type variable is unless it is generated
		// The type variables of a `where` are the first of the function's. One that nothing else in the function names is in
		// no type of it: the class is of the explicit type parameters alone, as with no `where`, and the variable is one of
		// the function's type that is not used.
		const int32 NumImplicitParams = ImplicitParamOutputs.Num();
		if (bUnion && NumImplicitParams > 0)
		{
			// TODO: a union
			return false;
		}
		for (int32 ParamOffset = 0; ParamOffset < NumImplicitParams; ++ParamOffset)
		{
			if (CountIdentifiers(DefinitionAst, State.TypeVariables[ParamOffset].Name) != 1)
			{
				// TODO: a type variable of a `where` that the type of a parameter or the class names: each call of the
				// function finds what it is from the arguments
				return false;
			}
		}

		TArray<uLang::CUTF8String> ParamNames;
		AddParamNamesLeftOfWhere(*InvocationAst->GetArgument(), ParamNames);
		const bool bHasOtherParam = Result.Params.ContainsByPredicate([](const FFunctionParam& Param) { return Param.ImplicitParam.IsNullOrEmpty(); });
		if (bHasOtherParam || ParamNames.Num() != Result.Params.Num())
		{
			// TODO: a parameter that is no type parameter, which AnalyzeParam reported; a type parameter with no name
			return false;
		}

		// The class of a function with no type variable is not parametric (IsParametric), and castable as a class of a module
		// is (CClass::IsCastable): no struct, and no class up its super class chain is `attribute`. The chain is read by the
		// names of the super types: the super types of a class up it may be made of this function.
		Verse::ETypeConstraintFlags Constraints = Verse::ETypeConstraintFlags::None;
		if (State.TypeVariables.Num() == NumImplicitParams && !bUnion)
		{
			EClassDefinitionKind ClassKind = EClassDefinitionKind::Class;
			const VerseInc::CExprMacroCall* ClassMacro = GetClassMacroCall(Context, *Declaration.Get(), ClassKind);
			bool bBuiltInSuperClass = false;
			if (ClassMacro == nullptr || !HasBuiltInSuperClassByName(Context, Declaration, bBuiltInSuperClass))
			{
				// TODO: a class whose super class chain the names do not tell
				return false;
			}
			if (ClassKind != EClassDefinitionKind::Struct && !bBuiltInSuperClass)
			{
				Constraints = Verse::ETypeConstraintFlags::Castable;
			}
		}

		// The class of a function is of its type variables, each of which is itself
		FTypeVariableSubstitutionList Substitutions;
		for (int32 Index = NumImplicitParams; Index < State.TypeVariables.Num(); ++Index)
		{
			const FFunctionTypeVariable& TypeVariable = State.TypeVariables[Index];
			Substitutions.Substitutions.Add(FTypeVariableSubstitution{TypeVariable.Variable, TypeVariable.Variable, TypeVariable.Variable});
		}
		FTypeDefinition ClassDefinition;
		ClassDefinition.Declaration = Declaration;
		ClassDefinition.ClassName = GetFunctionBodyMacroName(Declaration.Get()->Name, Result.Params);
		if (IsTooLongSymbol(ClassDefinition.ClassName.ToStringView()))
		{
			// As VerifyAddSymbol of GetFunctionBodyMacroName (LSA:9652). The name is not cut to what a symbol holds.
			ReportGlitch(Scope, DefinitionAst, VerseLegacy::EDiagnostic::ErrSemantic_TooLongIdentifier);
		}
		const TQueryHandle<FType> NegativeClass = bUnion ? TQueryHandle<FType>(Context.Execute(UnionTypeQuery, ClassDefinition, true, Substitutions))
			: TQueryHandle<FType>(Context.Execute(ClassTypeQuery, ClassDefinition, true, Substitutions));
		const TQueryHandle<FType> PositiveClass = bUnion ? TQueryHandle<FType>(Context.Execute(UnionTypeQuery, ClassDefinition, false, Substitutions))
			: TQueryHandle<FType>(Context.Execute(ClassTypeQuery, ClassDefinition, false, Substitutions));

		// The return types are flow types (ValidateFunctionBody): the body's type flows into the positive one, and into the negative
		// one what a use in the body would. The body's type is CExprClassDefinition::GetResultType: never concrete
		// (CClass::GetTypeType with no scope), and a parametric class is not castable (CClass::IsCastable). Of a union it is
		// that of CExprUnionDefinition: the type type of the negative union and the union. A call of the function in the ring
		// of its body is a use where a type is expected, and a union has no other: `type` flows into the negative one. So does
		// a call of a class's function in the value domain or signature of a member of a class of the ring, which makes no
		// instance. Of several functions of one ring the legacy compiler has it of the one it came to first alone.
		// What the body of a method does with a value of that type flows into it too, and is not read here.
		const TConstArrayView<TQueryHandle<FDefinition>> BodiesOfRing = Context.Execute(TypeDependenciesQuery, Project, Declaration).Get()->BodiesOfRing;
		const bool bUsedAsType = !BodiesOfRing.IsEmpty();
		OutReturnType.NegativeType = bUsedAsType
			? TQueryHandle<FType>(Context.Execute(TypeTypeQuery, Context.Execute(GlobalTypeQuery, ETypeKind::False), Context.Execute(GlobalTypeQuery, ETypeKind::Any), Verse::ETypeConstraintFlags::None))
			: TQueryHandle<FType>(Context.Execute(GlobalTypeQuery, ETypeKind::Any));
		OutReturnType.PositiveType = Context.Execute(TypeTypeQuery, NegativeClass, PositiveClass, Constraints);
		Result.bParametricTypeScope = true;
		return true;
	}

	// As SemanticTypeUtils::PositiveTypeConstraints of the type of types an expression has whose value is the type Type, with
	// Body the expression: of a type variable those of its bound, of the call of a parametric type those the callee returns,
	// and none of a type former and of a type alias. False if not handled.
	bool GetTypeLiteralConstraints(const FTypeExpressionScope& BodyScope, const VerseInc::CExpressionBase& Body, const FTypeExpression& Type, Verse::ETypeConstraintFlags& OutConstraints)
	{
		OutConstraints = Verse::ETypeConstraintFlags::None;
		if (GetNormalType(Type.PositiveType).Get()->As<FClassType>() != nullptr)
		{
			// A class, an instance of a parametric class and an alias of one: castable and concrete as the class is where
			// it is named (CClass::GetTypeType with the scope of the use), and of an alias where the alias is defined
			return GetTypeArgumentConstraints(Context, Project, BodyScope, Type, Body, OutConstraints);
		}
		if (Body.GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
		{
			for (const FFunctionParam& Param : Result.Params)
			{
				if (!Param.ImplicitParam.IsNullOrEmpty() && TQueryHandle<FType>(Param.ImplicitParam) == Type.PositiveType)
				{
					const FTypeVariableType& Variable = *Param.ImplicitParam.Get();
					OutConstraints = Variable.ExplicitParamVariable.IsNullOrEmpty() ? Verse::ETypeConstraintFlags::None : PositiveTypeConstraints(Variable);
				}
			}
			return true;
		}
		if (Body.GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation)
		{
			const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(Body);
			if (!Invocation.GetCallee() || GetTypeFormerCall(Context, Project, BodyScope, *Invocation.GetCallee()) != ETypeFormerCall::None)
			{
				return true;
			}
			const FParametricTypeCall Call = GetParametricTypeCall(Context, Project, BodyScope, Invocation);
			if (!Call.bParametricType)
			{
				return false;
			}
			const FFunctionSignature& Callee = *Context.Execute(FunctionSignatureQuery, Project, Call.Function).Get();
			const FTypeType* CalleeType = GetNormalType(Callee.PositiveType.Get()->ReturnType).Get()->As<FTypeType>();
			if (CalleeType == nullptr)
			{
				return false;
			}
			OutConstraints = CalleeType->Constraints;
		}
		return true;
	}

	// Whether Node, in the body of this function, has a call with an argument that is no call of a type former. A call
	// with no argument is of a function with no type variable, of which no instance is made.
	bool HasFunctionCall(const FTypeExpressionScope& BodyScope, const VerseInc::CAstNode& Node)
	{
		if (Node.GetNodeType() == VerseInc::EAstNodeType::Invoke_Invocation)
		{
			const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(Node);
			if (Invocation.GetCallee() && GetTypeFormerCall(Context, Project, BodyScope, *Invocation.GetCallee()) == ETypeFormerCall::None
				&& (!Invocation.GetArgument() || GetTupleTypeElements(Invocation).Num() != 0))
			{
				return true;
			}
		}
		bool bFound = false;
		Node.VisitChildrenLambda([this, &BodyScope, &bFound](const VerseInc::SAstVisitor&, const VerseInc::CAstNode& Child)
		{
			bFound = bFound || HasFunctionCall(BodyScope, Child);
		});
		return bFound;
	}

	// Whether Body, the body of this function, is one call of a parametric type with arguments that call nothing
	bool IsParametricTypeCall(const FTypeExpressionScope& BodyScope, const VerseInc::CExpressionBase& Body)
	{
		if (Body.GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
		{
			return false;
		}
		const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(Body);
		return Invocation.GetCallee() && Invocation.GetArgument() && GetTypeFormerCall(Context, Project, BodyScope, *Invocation.GetCallee()) == ETypeFormerCall::None
			&& !HasFunctionCall(BodyScope, *Invocation.GetArgument()) && GetParametricTypeCall(Context, Project, BodyScope, Invocation).bParametricType;
	}

	// Whether Invocation, in the body of this function, is a call of the function with its own type parameters, in their order
	bool IsCallWithOwnTypeParameters(const FTypeExpressionScope& BodyScope, const VerseInc::CExprInvocation& Invocation)
	{
		const FParametricTypeCall Call = GetParametricTypeCall(Context, Project, BodyScope, Invocation);
		if (!Call.bRingThroughBody || Call.Function != Declaration)
		{
			return false;
		}

		TArray<const VerseInc::CExpressionBase*> Arguments;
		const VerseInc::CExpressionBase& Argument = *Invocation.GetArgument();
		if (Argument.GetNodeType() == VerseInc::EAstNodeType::Invoke_MakeTuple)
		{
			for (const uLang::TSRef<VerseInc::CExpressionBase>& SubExpr : static_cast<const VerseInc::CExprMakeTuple&>(Argument).GetSubExprs())
			{
				Arguments.Add(SubExpr.Get());
			}
		}
		else
		{
			Arguments.Add(&Argument);
		}
		if (Arguments.Num() != Result.Params.Num())
		{
			return false;
		}
		for (int32 ParamIndex = 0; ParamIndex < Arguments.Num(); ++ParamIndex)
		{
			const TQueryHandle<FTypeVariableType>& TypeVariable = Result.Params[ParamIndex].ImplicitParam;
			FTypeExpression ArgumentType;
			if (Arguments[ParamIndex]->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
			{
				AnalyzeTypeExpression(Context, Project, BodyScope, *Arguments[ParamIndex], ArgumentType);
			}
			if (TypeVariable.IsNullOrEmpty() || ArgumentType.Kind != ETypeExpressionKind::IsType || ArgumentType.NegativeType.Identity != TypeVariable.Identity
				|| ArgumentType.PositiveType.Identity != TypeVariable.Identity)
			{
				return false;
			}
		}
		return true;
	}

	// What Node, the body of this function or a part of it, has of the function's name
	ESelfCall FindSelfCall(const FTypeExpressionScope& BodyScope, const VerseInc::CExpressionBase& Node)
	{
		if (CountIdentifiers(Node, uLang::CUTF8String(IdentifierAst->_Symbol.GetText())) == 0)
		{
			return ESelfCall::None;
		}
		const VerseInc::EAstNodeType NodeType = Node.GetNodeType();
		if (NodeType == VerseInc::EAstNodeType::Invoke_ArrayFormer)
		{
			return UnderTypeFormer(FindSelfCall(BodyScope, *static_cast<const VerseInc::CExprArrayTypeFormer&>(Node).GetInnerTypeAst()));
		}
		if (NodeType == VerseInc::EAstNodeType::Invoke_OptionFormer)
		{
			return UnderTypeFormer(FindSelfCall(BodyScope, *static_cast<const VerseInc::CExprOptionTypeFormer&>(Node).GetInnerTypeAst()));
		}
		if (NodeType == VerseInc::EAstNodeType::Invoke_MapFormer)
		{
			const VerseInc::CExprMapTypeFormer& Former = static_cast<const VerseInc::CExprMapTypeFormer&>(Node);
			const VerseInc::CExpressionBase* KeyType = GetMapKeyType(Former);
			if (KeyType == nullptr || FindSelfCall(BodyScope, *KeyType) != ESelfCall::None)
			{
				// TODO: the function as the key of a map, where the legacy compiler does not end (Constrain of the key to
				// `comparable`)
				return ESelfCall::NotHandled;
			}
			return UnderTypeFormer(FindSelfCall(BodyScope, *Former.ValueTypeAst()));
		}
		if (NodeType == VerseInc::EAstNodeType::Invoke_Arrow)
		{
			const VerseInc::CExprArrow& Arrow = static_cast<const VerseInc::CExprArrow&>(Node);
			return UnderTypeFormer(UnderTypeFormer(FindSelfCall(BodyScope, *Arrow.Domain())), UnderTypeFormer(FindSelfCall(BodyScope, *Arrow.Range())));
		}
		if (NodeType == VerseInc::EAstNodeType::Invoke_Invocation)
		{
			const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(Node);
			if (!Invocation.GetCallee())
			{
				return ESelfCall::NotHandled;
			}
			switch (GetTypeFormerCall(Context, Project, BodyScope, *Invocation.GetCallee()))
			{
			case ETypeFormerCall::Tuple:
			{
				ESelfCall Elements = ESelfCall::None;
				for (const VerseInc::CExpressionBase* Element : GetTupleTypeElements(Invocation))
				{
					Elements = UnderTypeFormer(Elements, UnderTypeFormer(FindSelfCall(BodyScope, *Element)));
				}
				return Elements;
			}
			case ETypeFormerCall::Subtype:
			case ETypeFormerCall::Generator:
				return UnderTypeFormer(FindSelfCall(BodyScope, *Invocation.GetArgument()));
			case ETypeFormerCall::None:
				return IsCallWithOwnTypeParameters(BodyScope, Invocation) ? ESelfCall::Call : ESelfCall::NotHandled;
			case ETypeFormerCall::CastableSubtype:
			case ETypeFormerCall::ConcreteSubtype:
			case ETypeFormerCall::CastableConcreteSubtype:
			case ETypeFormerCall::NotHandled:
			default:
				return ESelfCall::NotHandled;
			}
		}

		// TODO: the function's name anywhere else: as the argument of a class of a parametric type the legacy compiler
		// reports nothing, and of another function with no return type the type that one's body makes of it
		return ESelfCall::NotHandled;
	}

	// Where the members of the modules of the project, of a package that can see this function, have an identifier of the
	// function's name outside the function's own definition: a use of the function may be there. InTypes if each is the
	// callee of a call in a type of a definition from whose scope the name means this function alone (CountCallsInTypes).
	EOutsideUses GetUsesOutsideDefinition()
	{
		const uLang::CUTF8String FunctionName(IdentifierAst->_Symbol.GetText());
		const VerseInc::CAstNode* OwnRoot = Declaration.Get()->Node.Member.Get()->Ast.Root.Get();
		TArray<const VerseInc::CAstNode*> Roots;
		int32 NumIdentifiers = 0;
		int32 NumCallsInTypes = 0;
		bool bMeansThisFunction = true;
		for (const TQueryHandle<FModuleMembers>& Module : GetProjectModuleMembers(Context, Project))
		{
			for (const FModuleMember& ModuleMember : Module.Get()->Members)
			{
				for (const TQueryHandle<FDefinition>& Definition : ModuleMember.Declarations)
				{
					const SAstNodeRef& Node = Definition.Get()->Node;
					const TQueryHandle<FDesugaredPackage> Package = GetEnclosingScopePackage(Context, Project, *Definition.Get());
					if (Node.Member.IsNullOrEmpty() || Package.IsNullOrEmpty() || !CanSeeDefinition(Context, Project, Package, *Declaration.Get()))
					{
						continue;
					}
					const VerseInc::CAstNode* Root = Node.Member.Get()->Ast.Root.Get();
					if (!Roots.Contains(Root))
					{
						Roots.Add(Root);
						NumIdentifiers += CountIdentifiers(*Root, FunctionName) - (Root == OwnRoot ? CountIdentifiers(DefinitionAst, FunctionName) : 0);
					}

					const VerseInc::CExpressionBase* DefinitionNode = Node.Get();
					const int32 NumCalls = Definition != Declaration && DefinitionNode != nullptr && DefinitionNode->GetNodeType() == VerseInc::EAstNodeType::Definition
						? CountCallsInTypes(Context, static_cast<const VerseInc::CExprDefinition&>(*DefinitionNode), FunctionName) : 0;
					if (NumCalls > 0)
					{
						NumCallsInTypes += NumCalls;
						const FIdentifierLookup Lookup = LookupName(Context, Definition.Get()->Scope, FunctionName);
						bMeansThisFunction = bMeansThisFunction && Lookup.Kind == EIdentifierLookupKind::Scope && Lookup.Resolved.Kind == EResolvedKind::Definition
							&& Lookup.Resolved.Definition == Declaration;
					}
				}
			}
		}
		if (NumIdentifiers == 0)
		{
			return EOutsideUses::None;
		}
		return NumIdentifiers == NumCallsInTypes && bMeansThisFunction ? EOutsideUses::InTypes : EOutsideUses::NotHandled;
	}

	// As RequireTypeIsNotRecursive finds the types of this function, which has no return type and whose body is Body, to be
	// made of themselves, in the task of the function's definition (LSA:10355-10366, 22441-22452): the function alone is in
	// the ring of its body, and what its body denotes holds what a call of the function with its own type parameters returns
	// under type formers. In its own body the function is not generalized, and such a call returns the function's own
	// return types.
	bool IsMadeOfItself(const FTypeExpressionScope& BodyScope, const VerseInc::CExpressionBase& Body)
	{
		// TODO: a ring of more than one definition, where the legacy compiler reports the functions it comes to first, and
		// of the arguments between them ErrSemantic_IncompatibleArgument
		const FTypeDependencies& Dependencies = *Context.Execute(TypeDependenciesQuery, Project, Declaration).Get();
		return Dependencies.Ring.IsEmpty() && Dependencies.BodyRing.Num() == 1 && Dependencies.BodyRing[0] == Declaration
			&& FindSelfCall(BodyScope, Body) == ESelfCall::UnderTypeFormer;
	}

	// A function with no return type whose body is no class. Its return types are flow types that the type of its body flows
	// into (LSA:10062-10070, ValidateFunctionBody): of a body that is a type expression the type of types of what it
	// denotes, as the value of a type alias is read. Of any other body the parameters are kept for the analysis of the
	// body, which reports a body that is no type, and the signature is not handled. False if not handled.
	bool AnalyzeNoReturnType(FParamType& OutReturnType)
	{
		if (Declaration.IsNullOrEmpty() || !DefinitionAst.Value() || ExtensionParams.Num() > 0 || ImplicitParamOutputs.Num() > 0)
		{
			// TODO: the function of a `type{..}`, one with no body, an extension method and one with a `where`
			return false;
		}
		Result.Kind = EFunctionSignatureKind::NoReturnType;
		Result.Effects = Effects;

		// A function written in a body is in no ring of types: nothing outside its definition is analyzed with its body,
		// which is run where it is written, and what its body names is no definition of a body
		const bool bLocal = IsLocal(*Declaration.Get());
		const VerseInc::CExpressionBase* Body = bLocal ? DefinitionAst.Value().Get() : GetReturnTypeBody(Context, *Declaration.Get());
		if (Body == nullptr || (State.TypeVariables.Num() == 0 && bLocal && Result.Params.Num() != 0))
		{
			// TODO: the return types of a method, whose body is not among what the rings of types are found from, and of a
			// function written in a body that has parameters and no type variable.
			// A function with no type variable is not instantiated: each use is of the function itself, whose return type is
			// what its body denotes unless a use is analyzed with the body (MayBeUsedInBody).
			return false;
		}
		if (bLocal && CountIdentifiers(DefinitionAst, uLang::CUTF8String(IdentifierAst->_Symbol.GetText())) != 1)
		{
			// TODO: a function written in a body that names itself: a type made of itself, or a use of the function itself
			return false;
		}

		// Nothing is reported of the body here: FunctionBodyQuery analyzes it as the expression it is
		FTypeExpressionScope BodyScope = GetTypeScope();
		BodyScope.Glitches = nullptr;
		BodyScope.UseChecks = nullptr;
		BodyScope.MapKeys = nullptr;
		// The body of a function of a module with no parameter that is one call of a parametric type, of arguments that
		// call nothing: of a parametric class it is the instance of the arguments as they are written
		const bool bInstanceBody = !bLocal && Result.Params.IsEmpty() && IsParametricTypeCall(BodyScope, *Body);
		if (State.TypeVariables.Num() == 0 && !bInstanceBody && HasFunctionCall(BodyScope, *Body))
		{
			// TODO: a function with no type variable whose body calls a parametric type: it has no instance of its own, so
			// what each use of it is given flows into the one instance its body makes of the callee
			return false;
		}
		if (!bLocal && IsMadeOfItself(BodyScope, *Body))
		{
			switch (GetUsesOutsideDefinition())
			{
			case EOutsideUses::None:
				ReportGlitch(GetTypeScope(), DefinitionAst, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Recursive types are not yet implemented.");
				break;
			case EOutsideUses::InTypes:
				// Each use reports it on the function's definee, and the task of the definition, which the first use has
				// run, reports nothing (Instantiate, LSA:23857-23873; LSA:10355-10366)
				Result.Kind = EFunctionSignatureKind::MadeOfItself;
				break;
			case EOutsideUses::NotHandled:
			default:
				// TODO: a use in a body, which the legacy compiler analyzes after the task of the definition: both report.
				// And a name that may mean something else.
				break;
			}
			return false;
		}
		FTypeExpression BodyType;
		AnalyzeTypeExpression(Context, Project, BodyScope, *Body, BodyType);
		Verse::ETypeConstraintFlags Constraints = Verse::ETypeConstraintFlags::None;
		if (BodyType.Kind != ETypeExpressionKind::IsType || IsUnknownType(BodyType.NegativeType) || IsUnknownType(BodyType.PositiveType))
		{
			// TODO: a body the analysis of type expressions does not handle, and one in a ring of types that IsMadeOfItself
			// does not find: ErrSemantic_Unimplemented, "Recursive types are not yet implemented.", for a type that is made
			// of itself (RequireTypeIsNotRecursive, LSA:10362 and 23862)
			return false;
		}
		if (State.TypeVariables.Num() == 0 && bInstanceBody && HasFunctionCall(BodyScope, *Body) && GetNormalType(BodyType.PositiveType).Get()->As<FClassType>() == nullptr)
		{
			// TODO: as above, of a callee that is no parametric class
			return false;
		}
		if (!bLocal && MayBeUsedInBody(true))
		{
			// TODO: the return types of a function that is used in its own strongly connected component (Generalized)
			Result.Kind = EFunctionSignatureKind::UsedInBody;
			return false;
		}

		// After the test above: the constraints of a class are read from its super types, which then do not lead back here
		if (!GetTypeLiteralConstraints(BodyScope, *Body, BodyType, Constraints))
		{
			// TODO: as GetTypeLiteralConstraints
			return false;
		}

		// As ConstrainExpressionToType of the body to the return type (ValidateFunctionBody, LSA:9762-9767): what flows
		// into the return types is the type of the body with a type applied to it, where `void` is `true`
		FTypeRelationContext Relation{Context, Project, GetUploadedAtFNVersion(*State.Scope.Get()), &State};
		TQueryHandle<FType> ReturnType;
		if (!ApplyTypeToType(Relation, BodyScope.Scope, TQueryHandle<FType>(Context.Execute(TypeTypeQuery, BodyType.NegativeType, BodyType.PositiveType, Constraints)), ReturnType))
		{
			// TODO: as ApplyTypeToType
			return false;
		}
		OutReturnType.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Any);
		OutReturnType.PositiveType = ReturnType;
		return true;
	}

	// What the name of the archetype `c(int){..}` with its first clause denotes in BodyScope, as the call the legacy analyzer
	// makes of the two (LSA:20418-20427), which is no node of the source. False if not handled.
	bool AnalyzeConstructedInstance(const FTypeExpressionScope& BodyScope, const VerseInc::CExprMacroCall& Archetype, FTypeExpression& OutClassType)
	{
		const uLang::TSRef<VerseInc::CExprInvocation> Call = uLang::TSRef<VerseInc::CExprInvocation>::New(VerseInc::CExprInvocation::EBracketingStyle::Parentheses,
			uLang::TSPtr<VerseInc::CExpressionBase>(Archetype.Name()), MakeClauseExpression(Archetype.Clauses()[0]));
		if (!GetParametricTypeCall(Context, Project, BodyScope, *Call).bParametricType)
		{
			// TODO: a name that is no parametric type: a function with a return type, whose call is no type
			// (ErrSemantic_ExpectedType), a type, and a name that is not handled
			return false;
		}
		AnalyzeTypeExpression(Context, Project, BodyScope, *Call, OutClassType);
		return true;
	}

	// A constructor function with no return type. Its return types are flow types that the class of the archetype its body
	// is flows into (LSA:10062-10070, ValidateConstructorFunctionBody): the two types of that class, as the name of the
	// archetype is read in the function's scope, with its first clause where the archetype is of a call, `c(int){..}`. Of
	// any other body the parameters are kept for the analysis of the body, and the signature is not handled. False if not
	// handled.
	bool AnalyzeConstructorReturnType(FParamType& OutReturnType)
	{
		if (Declaration.IsNullOrEmpty() || !DefinitionAst.Value() || ExtensionParams.Num() > 0)
		{
			// TODO: a constructor with no body and one that is an extension method
			return false;
		}
		Result.Kind = EFunctionSignatureKind::NoReturnType;
		Result.Effects = Effects;
		if (IsExternalPackage(*Scope.Scope.Get()))
		{
			// TODO: a constructor of an external package must declare its return type (ErrSemantic_InvalidReturnType): nothing
			// flows into its return types
			return false;
		}

		// Nothing is reported of the name here: FunctionBodyQuery analyzes the archetype
		FTypeExpressionScope BodyScope = GetTypeScope();
		BodyScope.Glitches = nullptr;
		BodyScope.UseChecks = nullptr;
		FTypeExpression ClassType;
		if (const VerseInc::CExpressionBase* ClassName = GetConstructedClassName(Context, *Declaration.Get()))
		{
			AnalyzeTypeExpression(Context, Project, BodyScope, *ClassName, ClassType);
		}
		else if (const VerseInc::CExprMacroCall* Archetype = GetConstructedInstanceArchetype(Context, *Declaration.Get()))
		{
			// Nothing of the call is kept: it is no node of the source
			BodyScope.Values = nullptr;
			BodyScope.MapKeys = nullptr;
			BodyScope.Operands = nullptr;
			BodyScope.BodyFunctionUses = nullptr;
			if (!AnalyzeConstructedInstance(BodyScope, *Archetype, ClassType))
			{
				return false;
			}
		}
		else
		{
			// TODO: a body that is no archetype, into whose return types nothing flows
			return false;
		}
		if (ClassType.Kind != ETypeExpressionKind::IsType || IsUnknownType(ClassType.NegativeType) || IsUnknownType(ClassType.PositiveType))
		{
			// TODO: a name the analysis of type expressions does not handle, and one that is no type
			return false;
		}
		const TQueryHandle<FType> NegativeClass = GetNormalType(ClassType.NegativeType);
		const TQueryHandle<FType> PositiveClass = GetNormalType(ClassType.PositiveType);
		if (PositiveClass.Get()->Kind != ETypeKind::Class || AsPositive(Context, NegativeClass) != AsPositive(Context, PositiveClass))
		{
			// TODO: an interface, and a type that is no one class: a type parameter or a `concrete_subtype`, whose class is
			// looked up at runtime
			return false;
		}
		if (MayBeUsedInBody(false))
		{
			// TODO: the return types of a function that is used in its own strongly connected component (Generalized)
			Result.Kind = EFunctionSignatureKind::UsedInBody;
			return false;
		}

		OutReturnType.NegativeType = NegativeClass;
		OutReturnType.PositiveType = PositiveClass;
		return true;
	}

	// The types of the parameters, in the legacy compiler's order. False if not handled.
	bool AnalyzeParams(FParamType& OutParamType)
	{
		TGuardValue<bool> AnalyzingGuard(State.bAnalyzingParams, true);
		return ExtensionParams.Num() > 0 ? AnalyzeParamTuple(ExtensionParams, true, OutParamType) : AnalyzeParamExpression(*InvocationAst->GetArgument(), true, OutParamType);
	}

	// As the type task of AnalyzeFunctionDefinition: the types of the parameters, then the return type. False if not handled.
	bool AnalyzeTypes(FParamType& OutParamType, FParamType& OutReturnType)
	{
		if (!AnalyzeParams(OutParamType))
		{
			return false;
		}

		// An attribute class is no return type of a method (ValidateNonAttributeType): CheckFunctionDefinition's
		if (DefinitionAst.ValueDomain())
		{
			const VerseInc::CExpressionBase& ReturnTypeAst = *DefinitionAst.ValueDomain();
			if (IsCodeBlockInTypePosition(Context, GetTypeScope(), ReturnTypeAst))
			{
				// The return type is the code block the macro makes, whatever it denotes (LSA:10041-10047)
				ReportGlitch(Scope, ReturnTypeAst, VerseLegacy::EDiagnostic::ErrSemantic_MultipleReturnValuesUnsupported,
					uLang::CUTF8String("Multiple return values are not yet supported for function %s.", uLang::CUTF8String(IdentifierAst->_Symbol.GetText()).AsCString()));
			}
			return AnalyzeType(ReturnTypeAst, OutReturnType);
		}
		if (bMarkedAsConstructor)
		{
			return AnalyzeConstructorReturnType(OutReturnType);
		}

		// A function with no return type returns what its body is, which is known of a class and of a union alone: a parametric
		// type
		bool bClass = false;
		bool bUnion = false;
		const VerseInc::CExprMacroCall* MacroCall = nullptr;
		if (!Declaration.IsNullOrEmpty() && DefinitionAst.Value() && DefinitionAst.Value()->GetNodeType() == VerseInc::EAstNodeType::MacroCall)
		{
			MacroCall = static_cast<const VerseInc::CExprMacroCall*>(DefinitionAst.Value().Get());
			for (const uLang::CUTF8String& ClassMacro : Words.ClassMacros)
			{
				bClass |= VerseInc::IsPlainIdentifier(*MacroCall->Name(), ClassMacro);
			}
			bUnion = GetDefinitionMacro(Context, *MacroCall) == EDefinitionMacro::Union;
		}
		if (MacroCall != nullptr && IsLocal(*Declaration.Get()) && (bClass || GetDefinitionMacro(Context, *MacroCall) != EDefinitionMacro::None))
		{
			// A macro that defines a type or a module makes none of a function written in a body, an error the analysis of
			// that body reports: nothing flows into the return types, which are flow types (LSA:10062-10070)
			OutReturnType.NegativeType = Context.Execute(GlobalTypeQuery, ETypeKind::Any);
			OutReturnType.PositiveType = Context.Execute(GlobalTypeQuery, ETypeKind::False);
			return true;
		}
		if (bUnion)
		{
			// AnalyzeMacroCall_Union makes no union of a macro of another form, nor of a function that is in no module or snippet
			if (GetUnionMacroCall(Context, *Declaration.Get()) == nullptr)
			{
				return false;
			}
			return AnalyzeParametricType(true, OutReturnType);
		}
		if (!bClass)
		{
			return AnalyzeNoReturnType(OutReturnType);
		}
		if (Scope.Scope.Get()->Kind == EScopeKind::Class)
		{
			// A class in a class is an error, which FunctionBodyQuery reports (AnalyzeMacroCall_Class)
			return false;
		}
		if (!VerseInc::ValidateMacroForm(*MacroCall, VerseInc::ESimpleMacroForm::m1m2))
		{
			// AnalyzeMacroCall_Class makes no class
			return false;
		}
		return AnalyzeParametricType(false, OutReturnType);
	}

	void Analyze()
	{
		FParamType ParamType;
		FParamType ReturnType;
		const bool bHandled = AnalyzeFunctionDefinition() && AnalyzeTypes(ParamType, ReturnType);
		FinalizeImplicitParams();
		if (!bHandled || !AreInnerFunctionsDistinct(ParamType))
		{
			return;
		}

		if (State.TypeVariables.Num() > 0 && !Effects[EVerseEffect::Dictates] && !CanAccessEpicInternal(Context, Scope.Scope))
		{
			// As LSA:10446-10454. Of a method of the class of a parametric type with no type variable of its own,
			// CheckFunctionDefinition reports.
			ReportGlitch(Scope, DefinitionAst, VerseLegacy::EDiagnostic::ErrSemantic_Unimplemented, "Parametric <predicts> functions are not supported.");
		}

		// The uses of the type variables in these types are CheckFunctionDefinition's to check
		FTypeVariableList TypeVariables;
		for (const FFunctionTypeVariable& TypeVariable : State.TypeVariables)
		{
			TypeVariables.Variables.Add(TypeVariable.Variable);
		}
		Result.NegativeType = Context.Execute(FunctionTypeQuery, ParamType.PositiveType, ReturnType.NegativeType, Effects, TypeVariables, false, bClosed);
		Result.PositiveType = Context.Execute(FunctionTypeQuery, ParamType.NegativeType, ReturnType.PositiveType, Effects, TypeVariables, false, bClosed);
		Result.Effects = Effects;
		Result.NextUniqueSymbolId = NextUniqueSymbolId;
		Result.Kind = EFunctionSignatureKind::HasSignature;
	}
};
} // namespace

void BodyNameEdgesQuery(IQueryContext& Context, TOutputHandle<FBodyNameEdges> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Definition, bool bTypeBody, bool bClassFunctions)
{
	const FFunctionSignatureWords& Words = *Context.GetQueryData<FFunctionSignatureWords>();
	const FDefinition& Declaration = *Definition.Get();
	FBodyNameEdges Result;
	if (Declaration.Kind == EDeclarationKind::Module)
	{
		// The name of a module runs no definition: its members are found by their own names
		OutHandle.Finalize(MoveTemp(Result));
		return;
	}

	// A top-level member has the list of its names. A member of a `module{..}` body has the identifiers under it:
	// its top-level member's list has those of every other member of the body.
	const SAstNodeRef& Node = Declaration.Node;
	TArray<uLang::CUTF8String> Names;
	EClassDefinitionKind ClassKind = EClassDefinitionKind::Class;
	const bool bPlainType = bTypeBody && Declaration.Kind == EDeclarationKind::TypeDefinition && Node.Get()->GetNodeType() == VerseInc::EAstNodeType::Definition;
	const bool bClassFunction = bClassFunctions && Declaration.Kind == EDeclarationKind::Function
		&& Node.Get()->GetNodeType() == VerseInc::EAstNodeType::Definition && !static_cast<const VerseInc::CExprDefinition&>(*Node.Get()).ValueDomain();
	const VerseInc::CExprMacroCall* ClassMacro = bPlainType || bClassFunction ? GetClassMacroCall(Context, Declaration, ClassKind) : nullptr;
	const VerseInc::CExprMacroCall* PlainUnionMacro = bPlainType && ClassMacro == nullptr ? GetUnionMacroCall(Context, Declaration) : nullptr;
	if (ClassMacro != nullptr || PlainUnionMacro != nullptr)
	{
		AddIdentifierNames(*static_cast<const VerseInc::CExprDefinition&>(*Node.Get()).Element(), Names);
		AddIdentifierNames(ClassMacro != nullptr ? *ClassMacro->Name() : *PlainUnionMacro->Name(), Names);
		if (ClassMacro != nullptr && ClassMacro->Clauses().Num() > 1)
		{
			for (const uLang::TSRef<VerseInc::CExpressionBase>& SuperType : ClassMacro->Clauses()[0].Exprs())
			{
				AddIdentifierNames(*SuperType, Names);
			}
		}
	}
	else if (Node.Get() == Node.Member.Get()->Ast.Root.Get())
	{
		for (const uLang::CUTF8String& Name : Node.Member.Get()->Names.Get()->Texts)
		{
			Names.Add(Name);
		}
	}
	else
	{
		AddIdentifierNames(*Node.Get(), Names);
	}

	// The name of a variant of the union that is the body of a function is a definition its body's task makes, and
	// no use: it is followed only where it is written elsewhere in the function too
	if (const VerseInc::CExprMacroCall* UnionMacro = Declaration.Kind == EDeclarationKind::Function ? GetUnionMacroCall(Context, Declaration) : nullptr)
	{
		for (const uLang::TSRef<VerseInc::CExpressionBase>& Variant : UnionMacro->Clauses()[0].Exprs())
		{
			const VerseInc::CExpressionBase* Element = Variant->GetNodeType() == VerseInc::EAstNodeType::Definition
				? static_cast<const VerseInc::CExprDefinition&>(*Variant).Element().Get()
				: nullptr;
			if (Element != nullptr && Element->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
			{
				const uLang::CUTF8String VariantName(static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Element)._Symbol.GetText());
				if (CountIdentifiers(*Node.Get(), VariantName) == 1)
				{
					Names.Remove(VariantName);
				}
			}
		}
	}

	const TArray<TQueryHandle<FModuleMembers>> ProjectModules = GetProjectModuleMembers(Context, Project);
	TArray<TQueryHandle<FModuleMembers>> ModulesInScope;
	const TArray<TQueryHandle<FModuleMembers>>& NameModules = GetModulesInScope(Context, ProjectModules, Declaration, Names, ModulesInScope) ? ModulesInScope : ProjectModules;
	const auto AddDefinitionsOfName = [&NameModules, &Result](const uLang::CUTF8String& Name)
	{
		for (const TQueryHandle<FModuleMembers>& Module : NameModules)
		{
			if (const FModuleMember* ModuleMember = FindMember(*Module.Get(), Name))
			{
				for (const TQueryHandle<FDefinition>& MemberDeclaration : ModuleMember->Declarations)
				{
					Result.Definitions.Add(MemberDeclaration);
				}
			}
		}
	};
	for (const uLang::CUTF8String& Name : Names)
	{
		// As ResolveDefinition of the name, and of the names AnalyzeIdentifier makes of a field's
		Result.Names.Add(FOffsetString(Name));
		AddDefinitionsOfName(Name);
		Result.Ends.Add(Result.Definitions.Num());
		for (const FOffsetString& Prefix : Words.FieldOperatorPrefixes)
		{
			AddDefinitionsOfName(uLang::CUTF8String("%s%s%s", Prefix.AsCString(), Name.AsCString(), Words.FieldOperatorSuffix.AsCString()));
		}
		Result.Ends.Add(Result.Definitions.Num());
	}
	OutHandle.Finalize(MoveTemp(Result));
}

// What the body's analysis runs is the body and, through RunDefinitionTask, the definitions that an identifier in what is run
// means. So this follows every name of the body to every definition that has it in a module the name may mean a member
// of (GetModulesInScope): no fewer than are run.
// TODO: the functions the legacy compiler calls through CSemanticProgram, not by a name (_MapRemoveKey, _ComparableEqualOp)
// TODO: one finder with the walk of the class of a parametric type in ProjectTypeDependenciesQuery (AddClassTypeNames)
// Where Function has no type variable, the function of a class is followed to its signature and its super types alone: a
// use of Function in a member of that class is of the one function, in the ring of the class's body or not.
void FunctionUsedInBodyQuery(IQueryContext& Context, TOutputHandle<FFunctionUsedInBody> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Function,
	uLang::CUTF8String FunctionName, bool bTypeBody, bool bNoParameter, bool bNoTypeVariable)
{
	const FFunctionSignatureWords& Words = *Context.GetQueryData<FFunctionSignatureWords>();
	TArray<TQueryHandle<FDefinition>> Definitions;
	TSet<FQueryHash> Added;
	const auto AddDefinition = [&Definitions, &Added](const TQueryHandle<FDefinition>& Definition)
	{
		bool bAlreadyAdded = false;
		Added.Add(Definition.Identity, &bAlreadyAdded);
		if (!bAlreadyAdded)
		{
			Definitions.Add(Definition);
		}
	};
	AddDefinition(Function);
	for (const TQueryHandle<FModuleMembers>& Module : GetProjectModuleMembers(Context, Project))
	{
		for (const FOffsetString& Operator : Words.ImplicitOperators)
		{
			if (const FModuleMember* ModuleMember = FindMember(*Module.Get(), Operator))
			{
				for (const TQueryHandle<FDefinition>& Declaration : ModuleMember->Declarations)
				{
					AddDefinition(Declaration);
				}
			}
		}
	}

	FFunctionUsedInBody Result;
	const FUtf8StringView FunctionNameView(reinterpret_cast<const UTF8CHAR*>(FunctionName.AsCString()), FunctionName.ByteLen());
	for (int32 DefinitionIndex = 0; DefinitionIndex < Definitions.Num() && !Result.bMayBeUsed; ++DefinitionIndex)
	{
		const TQueryHandle<FDefinition> Definition = Definitions[DefinitionIndex];
		const bool bOwn = Definition == Function;
		const FBodyNameEdges& Edges = *Context.Execute(BodyNameEdgesQuery, Project, Definition, bTypeBody, bTypeBody && bNoTypeVariable && !bOwn).Get();
		int32 Begin = 0;
		for (int32 NameIndex = 0; NameIndex < Edges.Names.Num(); ++NameIndex)
		{
			int32 End = Edges.Ends[2 * NameIndex + 1];
			if (Edges.Names[NameIndex].ToView() == FunctionNameView)
			{
				// In the function's own definition it is the one identifier counted by the caller, and the calls of the other
				// functions of the name, which each such call runs
				const VerseInc::CExpressionBase* NamingNode = Definition.Get()->Node.Get();
				const int32 NumOtherCalls = bNoParameter && NamingNode != nullptr ? CountCallsWithArguments(*NamingNode, FunctionName) : 0;
				if (!bOwn && (NamingNode == nullptr || CountIdentifiers(*NamingNode, FunctionName) != NumOtherCalls))
				{
					Result.bMayBeUsed = true;
					break;
				}
				End = NumOtherCalls > 0 ? Edges.Ends[2 * NameIndex] : Begin;
			}
			for (int32 Index = Begin; Index < End; ++Index)
			{
				AddDefinition(Edges.Definitions[Index]);
			}
			Begin = Edges.Ends[2 * NameIndex + 1];
		}
	}
	OutHandle.Finalize(MoveTemp(Result));
}

bool IsMarkedAsConstructor(IQueryContext& Context, const VerseInc::CExprIdentifierUnresolved& FunctionName)
{
	return HasAttributeClassHack(FunctionName, Context.GetQueryData<FFunctionSignatureWords>()->ConstructorClass);
}

bool IsConstructorFunctionBody(IQueryContext& Context, const FDefinition& Class)
{
	if (Class.Kind != EDeclarationKind::Function)
	{
		return false;
	}
	const VerseInc::CExprIdentifierUnresolved* FunctionName = GetDefinedName(static_cast<const VerseInc::CExprDefinition&>(*Class.Node.Get()));
	return FunctionName != nullptr && IsMarkedAsConstructor(Context, *FunctionName);
}

const VerseInc::CExpressionBase* GetReturnTypeBody(IQueryContext& Context, const FDefinition& Function)
{
	const VerseInc::CExpressionBase* Node = Function.Node.Get();
	if (Function.Kind != EDeclarationKind::Function || Function.bVar || Function.bLive || !IsSourceMember(Function) || !IsModuleOrSnippet(*Function.Scope.Get())
		|| Node == nullptr || Node->GetNodeType() != VerseInc::EAstNodeType::Definition)
	{
		return nullptr;
	}
	const VerseInc::CExprDefinition& DefinitionAst = static_cast<const VerseInc::CExprDefinition&>(*Node);
	const VerseInc::CExprIdentifierUnresolved* FunctionName = GetDefinedName(DefinitionAst);
	if (DefinitionAst.ValueDomain() || !DefinitionAst.Value() || FunctionName == nullptr || IsMarkedAsConstructor(Context, *FunctionName))
	{
		return nullptr;
	}
	const VerseInc::CExpressionBase* Body = DefinitionAst.Value().Get();
	if (Body->GetNodeType() == VerseInc::EAstNodeType::MacroCall && GetDefinitionMacro(Context, static_cast<const VerseInc::CExprMacroCall&>(*Body)) != EDefinitionMacro::None)
	{
		return nullptr;
	}
	return Body;
}

bool IsTypeFunctionWithNoParameter(IQueryContext& Context, const FDefinition& Function)
{
	if (GetReturnTypeBody(Context, Function) == nullptr)
	{
		return false;
	}
	const VerseInc::CExpressionBase* Element = static_cast<const VerseInc::CExprDefinition&>(*Function.Node.Get()).Element().Get();
	if (Element == nullptr || Element->GetNodeType() != VerseInc::EAstNodeType::Invoke_Invocation)
	{
		return false;
	}
	const VerseInc::CExprInvocation& Invocation = static_cast<const VerseInc::CExprInvocation&>(*Element);
	return Invocation.GetArgument() && GetTupleTypeElements(Invocation).Num() == 0;
}

// The body of Function, a function of a module marked `constructor` with no return type, where it is a macro call that
// defines no type and no module. Null of any other.
static const VerseInc::CExprMacroCall* GetConstructorBodyMacro(IQueryContext& Context, const FDefinition& Function)
{
	const VerseInc::CExpressionBase* Node = Function.Node.Get();
	if (Function.Kind != EDeclarationKind::Function || Function.bVar || Function.bLive || !IsSourceMember(Function) || !IsModuleOrSnippet(*Function.Scope.Get())
		|| Node == nullptr || Node->GetNodeType() != VerseInc::EAstNodeType::Definition)
	{
		return nullptr;
	}
	const VerseInc::CExprDefinition& DefinitionAst = static_cast<const VerseInc::CExprDefinition&>(*Node);
	const VerseInc::CExprIdentifierUnresolved* FunctionName = GetDefinedName(DefinitionAst);
	if (DefinitionAst.ValueDomain() || !DefinitionAst.Value() || FunctionName == nullptr || !IsMarkedAsConstructor(Context, *FunctionName)
		|| DefinitionAst.Value()->GetNodeType() != VerseInc::EAstNodeType::MacroCall)
	{
		return nullptr;
	}
	const VerseInc::CExprMacroCall& Body = static_cast<const VerseInc::CExprMacroCall&>(*DefinitionAst.Value());
	return GetDefinitionMacro(Context, Body) == EDefinitionMacro::None ? &Body : nullptr;
}

const VerseInc::CExpressionBase* GetConstructedClassName(IQueryContext& Context, const FDefinition& Function)
{
	const VerseInc::CExprMacroCall* Body = GetConstructorBodyMacro(Context, Function);
	if (Body == nullptr || !VerseInc::ValidateMacroForm(*Body, VerseInc::ESimpleMacroForm::m1))
	{
		return nullptr;
	}
	return Body->Name().Get();
}

const VerseInc::CExprMacroCall* GetConstructedInstanceArchetype(IQueryContext& Context, const FDefinition& Function)
{
	const VerseInc::CExprMacroCall* Body = GetConstructorBodyMacro(Context, Function);
	if (Body == nullptr || !VerseInc::ValidateMacroForm(*Body, VerseInc::ESimpleMacroForm::m2) || IsMacroClauseCodeBlock(Body->Clauses()[0]))
	{
		return nullptr;
	}
	return Body;
}

FFunctionDefinitionEffects GetFunctionDefinitionEffects(IQueryContext& Context, const FScope& Scope, const FBuiltInTable& Table, const VerseInc::CExprDefinition& Definition,
	const VerseInc::CExprInvocation& Invocation, FGlitchList* Glitches)
{
	check(Invocation.GetCallee() && Invocation.GetCallee()->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved);
	FFunctionDefinitionEffects Result;
	Result.bMarkedAsConstructor = IsMarkedAsConstructor(Context, static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Invocation.GetCallee()));
	Result.bParametricType = !Result.bMarkedAsConstructor && !Definition.ValueDomain();
	Result.DefaultEffects = Result.bParametricType ? Table.EffectSets.ParametricTypeDefault : Table.EffectSets.FunctionDefault;
	Result.Effects = GetEffectsFromAttributes(Scope, Invocation, Table, Result.DefaultEffects, Glitches);
	return Result;
}

bool MakeFunctionState(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprDefinition& Definition, FFunctionState& OutState)
{
	const FFunctionSignatureWords& Words = *Context.GetQueryData<FFunctionSignatureWords>();
	const FBuiltInTable& Table = *Context.Execute(BuiltInTableQuery).Get();

	// What AnalyzeFunctionSignature does up to the return type, which does not read the declaration
	const TQueryHandle<FDefinition> NoDeclaration;
	FFunctionSignature Signature;
	FSignatureAnalysis Analysis{Context, Project, Scope, Definition, NoDeclaration, Words, Table, Signature, OutState};
	const bool bDefined = Analysis.AnalyzeFunctionDefinition();
	if (bDefined)
	{
		FParamType ParamType;
		Analysis.AnalyzeParams(ParamType);
	}
	Analysis.FinalizeImplicitParams();
	return bDefined;
}

bool MakeParametricTypeState(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Function, FFunctionState& OutState)
{
	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Function).Get();
	if (Signature.Kind != EFunctionSignatureKind::HasSignature || !Signature.bParametricTypeScope)
	{
		return false;
	}

	OutState.Function = Function;
	OutState.Scope = Context.Execute(ScopeQuery, MakeFunctionScopeKey(Function));
	OutState.bDefined = true;

	const FFunctionMembers& Members = *Context.Execute(FunctionMembersQuery, Function).Get();
	for (const FFunctionParam& Param : Signature.Params)
	{
		// Every parameter of a parametric type is an explicit type parameter with a name (AnalyzeParametricClass)
		check(!Param.ImplicitParam.IsNullOrEmpty());
		const FFunctionMember* Member = Members.Members.FindByPredicate([&Param](const FFunctionMember& Candidate) { return Candidate.Node.Hash == Param.Node.Id.Hash; });
		check(Member != nullptr);

		const FTypeVariableType& Variable = *Param.ImplicitParam.Get();
		OutState.TypeVariables.Add(FFunctionTypeVariable{Member->Definition, Variable.Name, Param.ImplicitParam});
		OutState.TypeVariables.Add(FFunctionTypeVariable{TQueryHandle<FDefinition>(), Variable.NegativeTypeVariable.Get()->Name, Variable.NegativeTypeVariable});

		// The names CreateExplicitTypeVariables generated, in its order: a method of the class sees them (GenerateUniqueName)
		OutState.GeneratedNames.Add(Variable.NegativeTypeVariable.Get()->Name);
		OutState.GeneratedNames.Add(Param.Name);
	}
	return true;
}

bool MakeBodyFunctionState(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const TQueryHandle<FDefinition>& Function, FFunctionState& OutState)
{
	const FFunctionSignature& Signature = *Context.Execute(FunctionSignatureQuery, Project, Function).Get();
	const bool bHasSignature = Signature.Kind == EFunctionSignatureKind::HasSignature;
	if (!Signature.HasParams() || Signature.bParametricTypeScope)
	{
		// TODO: a signature that is not handled, and the function of a parametric type (_bIsParametricTypeScope, LSA:6225, 7118), whose value is its class
		return false;
	}

	// The type variables in the order the signature made them, which the function's type keeps. A function with no return
	// type has those of its explicit type parameters alone (CreateExplicitTypeVariables).
	TArray<TQueryHandle<FTypeVariableType>> TypeVariables;
	if (bHasSignature)
	{
		TypeVariables = Signature.PositiveType.Get()->TypeVariables.ToArray();
	}
	else
	{
		for (const FFunctionParam& Param : Signature.Params)
		{
			if (!Param.ImplicitParam.IsNullOrEmpty())
			{
				TypeVariables.Add(Param.ImplicitParam);
				TypeVariables.Add(Param.ImplicitParam.Get()->NegativeTypeVariable);
			}
		}
	}

	OutState.Function = Function;
	OutState.Scope = Context.Execute(ScopeQuery, MakeFunctionScopeKey(Function));
	OutState.bDefined = true;

	const FFunctionMembers& Members = *Context.Execute(FunctionMembersQuery, Function).Get();
	const auto FindParamDefinition = [&Members](const FFunctionParam& Param)
	{
		const FFunctionMember* Member = Members.Members.FindByPredicate([&Param](const FFunctionMember& Candidate) { return Candidate.Node.Hash == Param.Node.Id.Hash; });
		return Member != nullptr ? Member->Definition : TQueryHandle<FDefinition>();
	};

	for (const TQueryHandle<FTypeVariableType>& TypeVariable : TypeVariables)
	{
		const FTypeVariableType& Variable = *TypeVariable.Get();
		FFunctionTypeVariable& StateVariable = OutState.TypeVariables.AddDefaulted_GetRef();
		StateVariable.Name = Variable.Name;
		StateVariable.Variable = TypeVariable;
		if (const FFunctionParam* Param = Signature.Params.FindByPredicate([&TypeVariable](const FFunctionParam& Candidate) { return Candidate.ImplicitParam == TypeVariable; }))
		{
			// Of an explicit type parameter (CreateExplicitTypeVariables), whose second variable has no definition
			StateVariable.Definition = Param->Node.Member.Identity.IsZero() ? TQueryHandle<FDefinition>() : FindParamDefinition(*Param);
		}
		else if (!Signature.Params.ContainsByPredicate(
					 [&TypeVariable](const FFunctionParam& Candidate) { return !Candidate.ImplicitParam.IsNullOrEmpty() && Candidate.ImplicitParam.Get()->NegativeTypeVariable == TypeVariable; }))
		{
			// Of a `where` (CreateImplicitParamTypeVariable)
			if (Algo::CountIf(TypeVariables, [&Variable](const TQueryHandle<FTypeVariableType>& Other) { return Other.Get()->Name == Variable.Name; }) > 1)
			{
				// TODO: two variables of one name, each of a definition of its own
				return false;
			}
			const FFunctionMember* Member = Members.Members.FindByPredicate(
				[&Variable](const FFunctionMember& Candidate) { return Candidate.Name == Variable.Name && Candidate.Definition.Get()->Kind == EDeclarationKind::TypeVariable; });
			if (Member == nullptr)
			{
				// TODO: a variable with a generated name, which has no definition, and a `where` in the type of a parameter
				// that is a function, whose variable is no member of this function (CreateImplicitParamTypeVariable, LSA:8903)
				return false;
			}
			StateVariable.Definition = Member->Definition;
		}
	}

	OutState.NextUniqueSymbolId = Signature.NextUniqueSymbolId;
	for (const FFunctionParam& Param : Signature.Params)
	{
		if (!Param.ImplicitParam.IsNullOrEmpty())
		{
			// The names CreateExplicitTypeVariables generated
			OutState.GeneratedNames.Add(Param.ImplicitParam.Get()->NegativeTypeVariable.Get()->Name);
			OutState.GeneratedNames.Add(Param.Name);
		}
		else if (Param.Node.Member.Identity.IsZero())
		{
			// The name GenerateUnnamedParamName generated
			OutState.GeneratedNames.Add(Param.Name);
		}
		else if (const TQueryHandle<FDefinition> Definition = FindParamDefinition(Param); !Definition.Identity.IsZero())
		{
			OutState.DataParams.Add(Definition);
			OutState.DataParamTypes.Add(Param.PositiveType);
		}
	}
	return true;
}

void AnalyzeFunctionSignature(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, const FTypeExpressionScope& Scope, const VerseInc::CExprDefinition& Definition, const TQueryHandle<FDefinition>& Declaration, FFunctionSignature& Result)
{
	const FFunctionSignatureWords& Words = *Context.GetQueryData<FFunctionSignatureWords>();
	const FBuiltInTable& Table = *Context.Execute(BuiltInTableQuery).Get();

	// What is known of a function of a `type{..}` is kept with the function whose signature it is in, for the identifier dump
	FFunctionState OwnState;
	FFunctionState& State = Scope.Function != nullptr ? *Scope.Function->Inner.Add_GetRef(MakeUnique<FFunctionState>()) : OwnState;

	FSignatureAnalysis Analysis{Context, Project, Scope, Definition, Declaration, Words, Table, Result, State};
	Analysis.Analyze();
	if (Result.Kind != EFunctionSignatureKind::HasSignature)
	{
		// Why it is not handled is kept, and the parameters and the effects of a function with no return type
		const EFunctionSignatureKind Kind = Result.Kind;
		TOffsetArray<FFunctionParam> Params;
		FEffectSet Effects;
		if (Kind == EFunctionSignatureKind::NoReturnType || Kind == EFunctionSignatureKind::MadeOfItself)
		{
			Params = MoveTemp(Result.Params);
			Effects = Result.Effects;
		}
		Result = FFunctionSignature();
		Result.Kind = Kind;
		Result.Params = MoveTemp(Params);
		Result.Effects = Effects;
	}
}

void FunctionSignatureQuery(IQueryContext& Context, TOutputHandle<FFunctionSignature> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Definition)
{
	const FDefinition& Declaration = *Definition.Get();
	check(Declaration.Kind == EDeclarationKind::Function);

	const VerseInc::CExpressionBase* Node = Declaration.Node.Get();
	check(Node != nullptr && Node->GetNodeType() == VerseInc::EAstNodeType::Definition);

	// A method is analyzed as a function of a module, from the function's scope in the class's (AnalyzeMemberDefinitions,
	// LSA:4778-4789). Its type task reads nothing of a method it overrides.
	FFunctionSignature Result;
	FFunctionState ClassFunction;
	FEnclosingFunctionStates EnclosingFunctions;
	FTypeExpressionScope Scope;
	FGlitchList Glitches;
	if (IsLocal(Declaration) ? GetLocalFunctionScope(Context, Project, Declaration, EnclosingFunctions, Scope)
							 : GetMemberScope(Context, Project, Declaration.Scope, Declaration.Node, ClassFunction, Scope))
	{
		Scope.Glitches = &Glitches;
		AnalyzeFunctionSignature(Context, Project, Scope, static_cast<const VerseInc::CExprDefinition&>(*Node), Definition, Result);
	}
	FinalizeWithGlitches(OutHandle, MoveTemp(Result), MoveTemp(Glitches));
}
