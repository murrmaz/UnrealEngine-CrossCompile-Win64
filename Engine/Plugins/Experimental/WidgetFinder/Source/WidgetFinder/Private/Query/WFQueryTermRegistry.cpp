// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Query/WFQueryTermRegistry.h"
#include "Internationalization/Internationalization.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CString.h"
#include "Misc/StringBuilder.h"
#include "Query/WFQuery.h"
#include "Query/WFQueryParamRules.h"
#include "WFCoreRecord.h"
#include "WFExtensions.h"
#include "WFLog.h"

#define LOCTEXT_NAMESPACE "WFQueryTermRegistry"

namespace UE::WidgetFinder::Private
{
	namespace TermRegistry
	{
		/**
		 * Ids are stored as numbers and matched as the hex text the stableid and parentid fields return,
		 * formatted on the stack so a pass over every record allocates nothing.
		 * An invalid id, a window root's parent, is empty text, as its field is.
		 */
		static bool MatchWidgetId(const FQueryNode& Node, FWidgetId Id)
		{
			if (Node.Params.IsEmpty())
			{
				return false;
			}

			TStringBuilder<32> Hex;
			if (Id.IsValid())
			{
				Id.AppendString(Hex);
			}
			return Matcher::MatchStringField(Node.Params[0], Hex);
		}

		/** One literal parameter. Glob is String-only, and Rule names an optional constraint on the value. */
		static FQueryParam LiteralParam(const TCHAR* Name, EWidgetFinderQueryParamType Type, FText Description, FName Rule = NAME_None)
		{
			FQueryParam Param;
			Param.Name = Name;
			Param.Type = Type;
			Param.Description = MoveTemp(Description);
			Param.Rule = Rule;
			Param.bAllowPartialMatch = (Type == EWidgetFinderQueryParamType::String) && Rule.IsNone();
			return Param;
		}

		/** A variadic sub-query parameter: a combinator's operands, or a relationship's target. */
		static FQueryParam QueryParam(const TCHAR* Name, bool bVariadic, FText Description)
		{
			FQueryParam Param;
			Param.Name = Name;
			Param.Type = EWidgetFinderQueryParamType::Query;
			Param.bVariadic = bVariadic;
			Param.Description = MoveTemp(Description);
			return Param;
		}

		/**
		 * An aggregate copies its one value into each member's first param, so a member needs exactly
		 * one required argument and it must be that first one. Optional ones beyond it are fine.
		 */
		static bool CanJoinAggregate(const FQueryCallableTerm& Term)
		{
			int32 RequiredCount = 0;
			for (const FQueryParam& Param : Term.Params)
			{
				RequiredCount += Param.bOptional ? 0 : 1;
			}
			return RequiredCount == 1 && !Term.Params[0].bOptional;
		}

		/** Makes Term a member of the aggregate it names, or says why it cannot be one. */
		static void JoinAggregate(FQueryAggregateTerm& AggregateTerm, const FQueryCallableTerm& Term)
		{
			if (CanJoinAggregate(Term))
			{
				AggregateTerm.Members.AddUnique(Term.Name);
			}
			else
			{
				UE_LOGF(LogWidgetFinder, Warning,
					"Term '%ls' names the aggregate '%ls' but cannot join it: a member takes exactly one required argument, the first one.",
					*Term.Name.ToString(), *AggregateTerm.Name.ToString());
			}
		}

		/** One parameter's placeholder in a term signature. The catalog Description carries the legend. */
		static FString ParamSpec(const FQueryParam& Param)
		{
			FString Spec;
			switch (Param.Type)
			{
			// Bool spells its values out rather than naming a rule: true|false is the type, not a constraint
			// on it, and the validator parses those two tokens directly.
			case EWidgetFinderQueryParamType::Bool:   Spec = TEXT("bool: true|false"); break;
			case EWidgetFinderQueryParamType::Int:    Spec = TEXT("int"); break;
			// Wrapped in the wildcard it accepts, so the token looks like what a globbing argument may be.
			case EWidgetFinderQueryParamType::String: Spec = Param.bAllowPartialMatch ? TEXT("*string*") : TEXT("string"); break;
			case EWidgetFinderQueryParamType::Query:  Spec = TEXT("Q"); break;
			case EWidgetFinderQueryParamType::Path:   Spec = TEXT("P"); break;
			}
			// A constrained value states its domain after the type, as bool does.
			if (const FQueryParamRule* Rule = FQueryParamRuleRegistry::Get().FindRule(Param.Rule))
			{
				Spec += FString::Printf(TEXT(": %s"), *Rule->GetSignatureText().ToString());
			}
			// A globbing string already shows its wildcard, and Query and Path are structural.
			const bool bMatchAnyWorthSaying = Param.Type != EWidgetFinderQueryParamType::Query
				&& Param.Type != EWidgetFinderQueryParamType::Path
				&& !(Param.Type == EWidgetFinderQueryParamType::String && Param.bAllowPartialMatch);
			if (bMatchAnyWorthSaying && Param.bAllowMatchAny)
			{
				Spec += TEXT("|*");
			}
			if (Param.bVariadic)
			{
				Spec = Spec + TEXT(" [, ") + Spec + TEXT(", ...]");
			}
			return Spec;
		}

		/** Reads one FRecord member as is, for the fields that need no conversion. */
		template <auto Member>
		static void ReadMember(const FRecord& Record, const FQueryField& Field, TMap<FString, FVariant>& OutFields)
		{
			OutFields.Add(Field.Key, FVariant(Record.*Member));
		}

		/** A stored meta string as the field's typed value, parsed the way the meta matcher reads it. */
		static FVariant MetaFieldValue(const FString& Stored, EWidgetFinderQueryFieldType Type)
		{
			switch (Type)
			{
			case EWidgetFinderQueryFieldType::Int:  return FVariant(FCString::Atoi(*Stored));
			case EWidgetFinderQueryFieldType::Bool: return FVariant(Stored.Equals(TEXT("true"), ESearchCase::IgnoreCase));
			default:                                return FVariant(Stored);
			}
		}

		/**
		 * By comparison index, so a layered brush field returns every layer, brushname_1 for layer 1.
		 * The key is rebuilt from the field's Key and the layer number, the stored FName's case not being reliable.
		 */
		static void ReadMetaField(const FRecord& Record, const FQueryField& Field, TMap<FString, FVariant>& OutFields)
		{
			for (const TPair<FName, FString>& Pair : Record.Meta)
			{
				if (Pair.Key.GetComparisonIndex() == Field.Name.GetComparisonIndex())
				{
					const int32 Number = Pair.Key.GetNumber();
					FString Key = Number == NAME_NO_NUMBER_INTERNAL
						? Field.Key
						: FString::Printf(TEXT("%s_%d"), *Field.Key, NAME_INTERNAL_TO_EXTERNAL(Number));
					OutFields.Add(MoveTemp(Key), MetaFieldValue(Pair.Value, Field.Type));
				}
			}
		}

		/** The field a meta term reads, sharing its name and typed from its value parameter. */
		static FQueryField MakeMetaField(const FQueryCallableTerm& Term)
		{
			FQueryField Field;
			Field.Name = Term.Name;
			Field.Description = Term.Description;
			Field.Read = &ReadMetaField;
			Field.bReadsMeta = true;
			if (!Term.Params.IsEmpty())
			{
				switch (Term.Params[0].Type)
				{
				case EWidgetFinderQueryParamType::Int:  Field.Type = EWidgetFinderQueryFieldType::Int; break;
				case EWidgetFinderQueryParamType::Bool: Field.Type = EWidgetFinderQueryFieldType::Bool; break;
				default:                                Field.Type = EWidgetFinderQueryFieldType::String; break;
				}
			}
			return Field;
		}

		/** Synthesize a term's usage signature from its params. */
		static FString BuildSignature(const FQueryCallableTerm& Term)
		{
			FString Inner;
			for (const FQueryParam& Param : Term.Params)
			{
				const FString Spec = ParamSpec(Param);
				if (Param.bOptional)
				{
					Inner += Inner.IsEmpty() ? FString::Printf(TEXT("[%s]"), *Spec) : FString::Printf(TEXT(" [, %s]"), *Spec);
				}
				else
				{
					Inner += Inner.IsEmpty() ? Spec : FString::Printf(TEXT(", %s"), *Spec);
				}
			}
			return FString::Printf(TEXT("%s(%s)"), *Term.Name.ToString(), *Inner);
		}
	}

	FQueryTermRegistry& FQueryTermRegistry::Get()
	{
		static FQueryTermRegistry Instance;
		return Instance;
	}

	FQueryTermRegistry::FQueryTermRegistry()
	{
		// Categories must exist before any term is added, the registration calls FindChecked their bucket.
		// Fields come next, since terms reference them. Both are heap-owned, so pointers stay stable.
		RegisterCategories();
		RegisterBuiltinFields();
		RegisterBuiltins();
	}

	void FQueryTermRegistry::RegisterQueryTermValue(FQueryCallableTerm Term)
	{
		AddTerm(EWidgetFinderQueryTermCategory::Value, MakeUnique<FQueryCallableTerm>(MoveTemp(Term)));
	}

	void FQueryTermRegistry::RegisterQueryTermMeta(FQueryCallableTerm Term)
	{
		if (Term.Match == nullptr)
		{
			Term.Match = Matcher::Meta; // looks this key up in Record.Meta
		}

		// A _N suffix marks layer N of a key (Meta::LayerKeyNumber), so the reader would take it for a layer.
		if (Term.Name.GetNumber() != NAME_NO_NUMBER_INTERNAL)
		{
			UE_LOGF(LogWidgetFinder, Warning, "Meta query term '%ls' ends in a number, which is reserved for arrays/layers, ignoring it.",
				*Term.Name.ToString());
			return;
		}

		// Its field shares its name, so whatever a query can match on it can also return. A name a term, an alias
		// or a field already uses rejects it whole. The field goes first because AddTerm drops unknown fields.
		const bool bTaken = FindTerm(Term.Name) != nullptr || FindField(Term.Name) != nullptr
			|| Term.Aliases.ContainsByPredicate([this](FName Alias) { return FindTerm(Alias) != nullptr; });
		if (bTaken || RegisterField(TermRegistry::MakeMetaField(Term)) == nullptr)
		{
			UE_LOGF(LogWidgetFinder, Warning, "Meta query term '%ls' uses a name a term, alias or field already has, ignoring it.",
				*Term.Name.ToString());
			return;
		}
		Term.Fields = { Term.Name };

		AddTerm(EWidgetFinderQueryTermCategory::Meta, MakeUnique<FQueryCallableTerm>(MoveTemp(Term)));
	}

	void FQueryTermRegistry::RegisterQueryTermCombinator(FQueryCallableTerm Term)
	{
		AddTerm(EWidgetFinderQueryTermCategory::Combinator, MakeUnique<FQueryCallableTerm>(MoveTemp(Term)));
	}

	void FQueryTermRegistry::RegisterQueryTermSelector(FQueryCallableTerm Term)
	{
		if (Term.Match == nullptr)
		{
			Term.Match = Matcher::Structural;
		}
		AddTerm(EWidgetFinderQueryTermCategory::Selector, MakeUnique<FQueryCallableTerm>(MoveTemp(Term)));
	}

	void FQueryTermRegistry::RegisterQueryTermAggregate(FQueryAggregateTerm Term)
	{
		if (Term.Match == nullptr)
		{
			Term.Match = Matcher::Aggregate;
		}
		// The concrete type, so Members survives. The base pointer still downcasts by Category.
		AddTerm(EWidgetFinderQueryTermCategory::Aggregate, MakeUnique<FQueryAggregateTerm>(MoveTemp(Term)));
	}

	void FQueryTermRegistry::RegisterQueryTermRelationship(FQueryRelationshipTerm Term)
	{
		if (Term.Match == nullptr)
		{
			Term.Match = Matcher::Structural;
		}
		// The concrete type, so Relation survives. The base pointer still downcasts by Category.
		AddTerm(EWidgetFinderQueryTermCategory::Relationship, MakeUnique<FQueryRelationshipTerm>(MoveTemp(Term)));
	}

	const FQueryCallableTerm* FQueryTermRegistry::AddTerm(EWidgetFinderQueryTermCategory Category, TUniquePtr<FQueryCallableTerm> Term)
	{
		using namespace TermRegistry;

		// The first registration of a name wins. A duplicate would list twice in the grammar while only one of
		// them ever resolved, the later Lookup entry shadowing the earlier term the catalog still owns.
		// RegisterMetaQueryTerm screens external meta keys; this covers every entry point, aliases included.
		auto IsTaken = [this](FName Name) { return Name.IsNone() || Lookup.Contains(Name); };
		if (IsTaken(Term->Name) || Term->Aliases.ContainsByPredicate(IsTaken))
		{
			UE_LOGF(LogWidgetFinder, Warning,
				"Query term '%ls' is unnamed, or it or one of its aliases is already registered; ignoring it.",
				*Term->Name.ToString());
			return nullptr;
		}

		Term->Category = Category;
		// A name no rule answers to constrains nothing, so it is dropped before BuildSignature would describe
		// a constraint that never runs. Only an externally registered term can get this wrong.
		for (FQueryParam& Param : Term->Params)
		{
			if (!Param.Rule.IsNone() && FQueryParamRuleRegistry::Get().FindRule(Param.Rule) == nullptr)
			{
				UE_LOGF(LogWidgetFinder, Warning,
					"Term '%ls' names an unregistered rule '%ls' on parameter '%ls'; the value goes unconstrained.",
					*Term->Name.ToString(), *Param.Rule.ToString(), *Param.Name.ToString());
				Param.Rule = NAME_None;
			}
		}
		Term->Signature = BuildSignature(*Term);

		// An unknown field would be listed in GetQuerySyntax without any request being able to name it.
		Term->Fields.RemoveAll([this, &Term](FName Field)
		{
			const bool bUnknown = FindField(Field) == nullptr;
			if (bUnknown)
			{
				UE_LOGF(LogWidgetFinder, Warning, "Term '%ls' references an unregistered field '%ls', dropping the reference.",
					*Term->Name.ToString(), *Field.ToString());
			}
			return bUnknown;
		});

		TArray<TUniquePtr<FQueryCallableTerm>>& Terms = Catalog.Categories.FindChecked(Category).Terms;
		const FQueryCallableTerm& Added = *Terms.Add_GetRef(MoveTemp(Term));

		// Indexed as it lands, not by re-walking the catalog per registration. Safe because the term is
		// heap-owned, so its address survives the array growing.
		Lookup.Add(Added.Name, &Added);
		for (const FName& Alias : Added.Aliases)
		{
			Lookup.Add(Alias, &Added);
		}

		// Membership is settled from both sides, so the order terms and aggregates register in does not matter.
		TArray<TUniquePtr<FQueryCallableTerm>>& AggregateTerms = Catalog.Categories.FindChecked(EWidgetFinderQueryTermCategory::Aggregate).Terms;
		if (Category == EWidgetFinderQueryTermCategory::Aggregate)
		{
			// A new aggregate takes the terms already registered that name it, eg: every built-in meta term for `any`.
			FQueryAggregateTerm& NewAggregate = static_cast<FQueryAggregateTerm&>(*AggregateTerms.Last());
			for (const TPair<EWidgetFinderQueryTermCategory, FQueryTermCategory>& CategoryEntry : Catalog.Categories)
			{
				for (const TUniquePtr<FQueryCallableTerm>& Candidate : CategoryEntry.Value.Terms)
				{
					if (Candidate.Get() != &NewAggregate && Candidate->Aggregates.Contains(NewAggregate.Name))
					{
						JoinAggregate(NewAggregate, *Candidate);
					}
				}
			}
		}

		// A new term joins the aggregates that already exist, eg: a meta term another module registers after `any`.
		for (const TUniquePtr<FQueryCallableTerm>& Existing : AggregateTerms)
		{
			if (Existing.Get() != &Added && Added.Aggregates.Contains(Existing->Name))
			{
				JoinAggregate(static_cast<FQueryAggregateTerm&>(*Existing), Added);
			}
		}
		return &Added;
	}

	void FQueryTermRegistry::RegisterCategories()
	{
		Catalog.Description = LOCTEXT("GrammarOverview",
			"Uniform prefix grammar: every term is name(args); combine with and()/or()/not(). A bare word (or "
			"(word)) is a free-text 'any' search over type/name/meta. Signature legend: Q = a nested sub-query, "
			"P = a selector path (//...), 'bool: true|false' / int / string = literal values, *string* = globs "
			"allowed here (plain string = exact tokens only), |* = the '*' match-any token is allowed (a "
			"globbing string accepts it too, its own form already showing so), ': x|y' or ': [min, max]' after "
			"the type = the values it accepts ('inf' being an unbounded end), [, x] = optional argument, "
			"x [, x, ...] = one or more. Text matches EXACTLY unless it globs, and an exact miss returns "
			"nothing rather than erroring: type(SButton) is exact, type(*Button*) contains, type(SButton*) a "
			"prefix. An EMPTY argument is not '*': '*' matches any value, empty matches an empty one, so "
			"text() finds widgets whose text is blank while text(*) finds every widget that has a text key "
			"at all, and not(text(*)) those with none. Only an unconstrained text value can be "
			"empty, so visible() and depth() are errors. Text is case-insensitive unless the argument is "
			"wrapped in [..]: name([Save]), or brushmattexname(*gear*, [Icon]) for one argument of several. "
			"Escape a literal special character with a backslash, "
			"brackets included: text(\\[Draft\\]). A request's Fields names what each match "
			"returns, from the 'fields' listed here with their types.");

		auto AddCategory = [this](EWidgetFinderQueryTermCategory Category, FText Description)
		{
			FQueryTermCategory Entry;
			Entry.Description = MoveTemp(Description);
			Catalog.Categories.Add(Category, MoveTemp(Entry));
		};

		AddCategory(EWidgetFinderQueryTermCategory::Value, LOCTEXT("CatValue",
			"Scalar record fields (type/name/visible/nth/position/...). Text values follow the glob/case rules; "
			"bool values take true|false (or * for either); int values a whole number (or * for any)."));
		AddCategory(EWidgetFinderQueryTermCategory::Meta, LOCTEXT("CatMeta",
			"Stored trait values emitted by per-type extractors (text/checked/brushname/tint/...); a key only "
			"matches widgets whose type emits it. Same text/glob/case rules as value terms."));
		AddCategory(EWidgetFinderQueryTermCategory::Aggregate, LOCTEXT("CatAggregate",
			"ORs a single value across several member fields at once - any(save) matches 'save' in type, name, "
			"or any meta text field."));
		AddCategory(EWidgetFinderQueryTermCategory::Combinator, LOCTEXT("CatCombinator",
			"Boolean composition over sub-queries: and(A, B), or(A, B), not(A). Variadic."));
		AddCategory(EWidgetFinderQueryTermCategory::Relationship, LOCTEXT("CatRelationship",
			"Match a widget by a related widget matching a sub-query. The bare term walks the whole axis; a "
			"count narrows it to exactly that far, so has(A) is any descendant and has(A, 1) a direct child. "
			"Variadic sugar: has(A, B) = and(has(A), has(B)) (two separate relatives); to constrain one "
			"relative by several conditions put the and inside: has(and(A, B)). innermost/outermost instead "
			"thin a stack of nested matches down to its deepest or topmost."));
		AddCategory(EWidgetFinderQueryTermCategory::Selector, LOCTEXT("CatSelector",
			"Match by a structural selector path from an ancestor: sel(//type(SWindow)//type(SButton))."));
	}

	const FQueryCallableTerm* FQueryTermRegistry::FindTerm(FName Name) const
	{
		const FQueryCallableTerm* const* Found = Lookup.Find(Name);
		return Found ? *Found : nullptr;
	}

	const FQueryField* FQueryTermRegistry::RegisterField(FQueryField Field)
	{
		if (Field.Name.IsNone() || Field.Read == nullptr || FieldLookup.Contains(Field.Name))
		{
			UE_LOGF(LogWidgetFinder, Warning, "Query field '%ls' is unnamed, has no reader, or is already registered, ignoring it.",
				*Field.Name.ToString());
			return nullptr;
		}

		Field.Key = Field.Name.ToString().ToLower();
		const FQueryField& Added = *Catalog.Fields.Add_GetRef(MakeUnique<FQueryField>(MoveTemp(Field)));
		FieldLookup.Add(Added.Name, &Added);
		return &Added;
	}

	const FQueryField* FQueryTermRegistry::FindField(FName Name) const
	{
		const FQueryField* const* Found = FieldLookup.Find(Name);
		return Found ? *Found : nullptr;
	}

	FQueryCallableTerm FQueryTermRegistry::MakeMetaTerm(FName Key, FText Description, EWidgetFinderQueryParamType ValueType,
		const TCHAR* MultiValueSeparator, FName Rule,
		FName ValueParamName, FText ValueParamDescription)
	{
		FQueryCallableTerm Term;
		Term.Name = Key;
		Term.Description = MoveTemp(Description);
		Term.MultiValueSeparator = MultiValueSeparator;
		// A meta value is content, so `any` searches it unless the caller takes it out.
		Term.Aggregates = { Aggregate::Any };
		// Match is left null for RegisterQueryTermMeta to fill in Matcher::Meta, which looks the term's name
		// up in Record.Meta. That is why a meta key and its term must be the same FName.

		FQueryParam Value;
		Value.Name = ValueParamName;
		Value.Type = ValueType;
		Value.Description = MoveTemp(ValueParamDescription);
		// Globs make sense over free text only; a constrained value wants one of the tokens the rule names,
		// which a partial glob could never be.
		Value.bAllowPartialMatch = ValueType == EWidgetFinderQueryParamType::String && Rule.IsNone();
		Value.Rule = Rule;
		Term.Params.Add(MoveTemp(Value));

		return Term;
	}

	void FQueryTermRegistry::RegisterBuiltinFields()
	{
		using namespace TermRegistry;
		using EType = EWidgetFinderQueryFieldType;

		auto Add = [this](FName Name, EType Type, FQueryFieldReader Read, FText Description)
		{
			FQueryField Field;
			Field.Name = Name;
			Field.Type = Type;
			Field.Read = Read;
			Field.Description = MoveTemp(Description);
			RegisterField(MoveTemp(Field));
		};

		// Named after the value term reading the same member, so what a query matches on it can return under that name.
		Add(Field::Type, EType::String, &ReadMember<&FRecord::Type>,
			LOCTEXT("FieldType", "Concrete Slate type, eg: SButton."));
		Add(Field::Name, EType::String, &ReadMember<&FRecord::Name>,
			LOCTEXT("FieldName", "Friendly name from reflection metadata, or the type when unnamed."));
		Add(Field::Path, EType::String, &ReadMember<&FRecord::Path>,
			LOCTEXT("FieldPath", "Canonical selector path, a valid query on its own. Long in deep UMG trees, so request it only when needed."));
		Add(Field::WindowTitle, EType::String, &ReadMember<&FRecord::WindowTitle>,
			LOCTEXT("FieldWindowTitle", "Title of the owning top-level window."));
		Add(Field::Src, EType::String, &ReadMember<&FRecord::SourceLocation>,
			LOCTEXT("FieldSrc", "Creation call site as an absolute path and line. Empty in Test and Shipping builds."));
		Add(Field::StableId, EType::String,
			[](const FRecord& Record, const FQueryField& QueryField, TMap<FString, FVariant>& OutFields)
			{
				OutFields.Add(QueryField.Key, FVariant(Record.StableId.ToString()));
			},
			LOCTEXT("FieldStableId", "Frame-stable identity as sixteen hex digits, as shown in the panel and the logs."));
		Add(Field::ParentId, EType::String,
			[](const FRecord& Record, const FQueryField& QueryField, TMap<FString, FVariant>& OutFields)
			{
				OutFields.Add(QueryField.Key, FVariant(Record.ParentId.IsValid() ? Record.ParentId.ToString() : FString()));
			},
			LOCTEXT("FieldParentId", "The parent's stableid, empty for a window root."));

		Add(Field::Visible, EType::Bool, &ReadMember<&FRecord::bVisible>,
			LOCTEXT("FieldVisible", "Currently visible in the live UI."));
		Add(Field::Enabled, EType::Bool, &ReadMember<&FRecord::bEnabled>,
			LOCTEXT("FieldEnabled", "Widget is enabled."));
		Add(Field::Hovered, EType::Bool, &ReadMember<&FRecord::bHovered>,
			LOCTEXT("FieldHovered", "Widget is hovered."));
		Add(Field::Focused, EType::Bool, &ReadMember<&FRecord::bFocused>,
			LOCTEXT("FieldFocused", "Widget has the keyboard focus of at least one user. One widget at most per user, usually a control inside a window, rarely the window itself (see windowactive for the window in front)."));
		Add(Field::Detached, EType::Bool, &ReadMember<&FRecord::bDetached>,
			LOCTEXT("FieldDetached", "Not in a visible top-level window, such as an inactive tab or a dismissed popup. Surface it before acting on it."));
		Add(Field::Focusable, EType::Bool, &ReadMember<&FRecord::bFocusable>,
			LOCTEXT("FieldFocusable", "Widget can receive keyboard focus."));
		Add(Field::Hoverable, EType::Bool, &ReadMember<&FRecord::bHoverable>,
			LOCTEXT("FieldHoverable", "Widget is hit-test visible."));
		Add(Field::CustomNav, EType::Bool, &ReadMember<&FRecord::bHasCustomNav>,
			LOCTEXT("FieldCustomNav", "Widget has explicit navigation rules."));
		Add(Field::Navigable, EType::Bool,
			[](const FRecord& Record, const FQueryField& QueryField, TMap<FString, FVariant>& OutFields)
			{
				OutFields.Add(QueryField.Key, FVariant(Record.IsNavigable()));
			},
			LOCTEXT("FieldNavigable", "Widget can be navigated to: focusable, hoverable and enabled."));

		Add(Field::Nth, EType::Int, &ReadMember<&FRecord::SiblingIndex>,
			LOCTEXT("FieldNth", "Index among the parent's children."));
		Add(Field::NthType, EType::Int, &ReadMember<&FRecord::TypeIndex>,
			LOCTEXT("FieldNthType", "Index among the parent's children of the same type."));
		Add(Field::Depth, EType::Int, &ReadMember<&FRecord::Depth>,
			LOCTEXT("FieldDepth", "Levels below the window root, which is 0."));
		Add(Field::LastSeenFrame, EType::Int, &ReadMember<&FRecord::LastSeenFrame>,
			LOCTEXT("FieldLastSeenFrame", "Store flush frame the record was last refreshed in, for diagnostics."));

		Add(Field::X, EType::Float, &ReadMember<&FRecord::PosX>,
			LOCTEXT("FieldX", "Absolute desktop-space left edge, in pixels."));
		Add(Field::Y, EType::Float, &ReadMember<&FRecord::PosY>,
			LOCTEXT("FieldY", "Absolute desktop-space top edge, in pixels."));
		Add(Field::AbsWidth, EType::Float, &ReadMember<&FRecord::AbsSizeX>,
			LOCTEXT("FieldAbsWidth", "Absolute DPI-scaled width in x/y space, so x, y, abswidth and absheight form the on-screen rect."));
		Add(Field::AbsHeight, EType::Float, &ReadMember<&FRecord::AbsSizeY>,
			LOCTEXT("FieldAbsHeight", "Absolute DPI-scaled height in x/y space."));
		Add(Field::LocalWidth, EType::Float, &ReadMember<&FRecord::SizeX>,
			LOCTEXT("FieldLocalWidth", "Local unscaled width, what size() matches."));
		Add(Field::LocalHeight, EType::Float, &ReadMember<&FRecord::SizeY>,
			LOCTEXT("FieldLocalHeight", "Local unscaled height, what size() matches."));
	}

	void FQueryTermRegistry::RegisterBuiltins()
	{
		using namespace TermRegistry;

		// --- Value terms: scalar record fields ---
		auto StringValue = [](FName Name, Matcher::FMatcherFn Match, FText Desc, TArray<FName> Aggregates = {})
		{
			FQueryCallableTerm Term;
			Term.Name = Name;
			Term.Fields = { Term.Name };
			Term.Description = MoveTemp(Desc);
			Term.Match = Match;
			Term.Aggregates = MoveTemp(Aggregates);
			Term.Params.Add(LiteralParam(TEXT("value"), EWidgetFinderQueryParamType::String,
				LOCTEXT("ParamStringValue", "Text to match (exact by default; * globs and matches any; wrapped in [..] case-sensitive; empty matches an empty value).")));
			return Term;
		};

		// Each supplies its matcher inline, bound to its record field, so nothing compares names at match
		// time. The handlers are captureless, converting to Matcher::FMatcherFn, and call the shared helpers.
		using FRec = FRecord;
		using FNode = FQueryNode;

		RegisterQueryTermValue(StringValue(Field::Type,
			[](const FRec& R, const FNode& N, const FGraph&) { return !N.Params.IsEmpty() && Matcher::MatchStringField(N.Params[0], R.Type); },
			LOCTEXT("TermType", "Widget class name, e.g. type(SButton)."), { Aggregate::Any }));
		RegisterQueryTermValue(StringValue(Field::Name,
			[](const FRec& R, const FNode& N, const FGraph&) { return !N.Params.IsEmpty() && Matcher::MatchStringField(N.Params[0], R.Name); },
			LOCTEXT("TermName", "Widget tag/debug name."), { Aggregate::Any }));
		RegisterQueryTermValue(StringValue(Field::Path,
			[](const FRec& R, const FNode& N, const FGraph&) { return !N.Params.IsEmpty() && Matcher::MatchStringField(N.Params[0], R.Path); },
			LOCTEXT("TermPath", "Canonical selector path identity.")));
		RegisterQueryTermValue(StringValue(Field::WindowTitle,
			[](const FRec& R, const FNode& N, const FGraph&) { return !N.Params.IsEmpty() && Matcher::MatchStringField(N.Params[0], R.WindowTitle); },
			LOCTEXT("TermWindowTitle", "Owning window's title.")));
		RegisterQueryTermValue(StringValue(Field::Src,
			[](const FRec& R, const FNode& N, const FGraph&) { return !N.Params.IsEmpty() && Matcher::MatchStringField(N.Params[0], R.SourceLocation); },
			LOCTEXT("TermSrc", "Creation call site, as the compiler's absolute path plus a line (glob it: *SMyPanel.cpp*).")));

		RegisterQueryTermValue(StringValue(Field::StableId,
			[](const FRecord& Record, const FQueryNode& Node, const FGraph&) { return TermRegistry::MatchWidgetId(Node, Record.StableId); },
			LOCTEXT("TermStableId", "Frame-stable identity, the sixteen hex digits the stableid field returns.")));
		RegisterQueryTermValue(StringValue(Field::ParentId,
			[](const FRecord& Record, const FQueryNode& Node, const FGraph&) { return TermRegistry::MatchWidgetId(Node, Record.ParentId); },
			LOCTEXT("TermParentId", "The parent's stableid, so parentid(<id>) lists a widget's direct children. Empty for a window root.")));

		// Not stored: a ref is minted for a returned match, so ref() resolves through the ref cache on each run.
		{
			FQueryCallableTerm Ref;
			Ref.Name = FName("ref");
			Ref.Description = LOCTEXT("TermRef", "The widget a ref returned by an earlier call names, e.g. ref(q_12). Combine it to search around that widget: under(ref(q_12)). Matches nothing once the widget is gone. A ref lasts only as long as its widget: a rebuilt widget gets a new ref, and refs are different per session, it is a temporary widget alias.");
			Ref.Match = &Matcher::BoundRef;
			FQueryParam RefParam = LiteralParam(TEXT("ref"), EWidgetFinderQueryParamType::String,
				LOCTEXT("ParamRef", "A ref as returned, e.g. q_12. No wildcards, and its case does not matter."));
			RefParam.bAllowPartialMatch = false;
			RefParam.bAllowMatchAny = false;
			Ref.Params.Add(MoveTemp(RefParam));
			RegisterQueryTermValue(MoveTemp(Ref));
		}

		auto BoolValue = [](FName Name, Matcher::FMatcherFn Match, FText Desc)
		{
			FQueryCallableTerm Term;
			Term.Name = Name;
			Term.Fields = { Term.Name };
			Term.Description = MoveTemp(Desc);
			Term.Match = Match;
			Term.Params.Add(LiteralParam(TEXT("state"), EWidgetFinderQueryParamType::Bool,
				LOCTEXT("ParamBoolState", "true, false, or * for either.")));
			return Term;
		};

		RegisterQueryTermValue(BoolValue(Field::Visible,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bVisible); }, LOCTEXT("TermVisible", "Widget is visible.")));
		RegisterQueryTermValue(BoolValue(Field::Enabled,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bEnabled); }, LOCTEXT("TermEnabled", "Widget is enabled.")));
		RegisterQueryTermValue(BoolValue(Field::Hovered,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bHovered); }, LOCTEXT("TermHovered", "Widget is hovered.")));
		RegisterQueryTermValue(BoolValue(Field::Focused,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bFocused); }, LOCTEXT("TermFocused", "Widget has the keyboard focus of at least one user. One widget at most per user, usually a control inside a window, rarely the window itself (see windowactive for the window in front).")));
		RegisterQueryTermValue(BoolValue(Field::Detached,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bDetached); }, LOCTEXT("TermDetached", "Widget is detached from the live tree.")));
		RegisterQueryTermValue(BoolValue(Field::Focusable,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bFocusable); }, LOCTEXT("TermFocusable", "Widget can receive focus.")));
		RegisterQueryTermValue(BoolValue(Field::Hoverable,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bHoverable); }, LOCTEXT("TermHoverable", "Widget is hit-test visible.")));
		RegisterQueryTermValue(BoolValue(Field::CustomNav,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.bHasCustomNav); }, LOCTEXT("TermCustomNav", "Widget has explicit navigation rules.")));
		// The engine's own test, derived from the stored primitives so it cannot drift from them.
		RegisterQueryTermValue(BoolValue(Field::Navigable,
			[](const FRec& R, const FNode& N, const FGraph&) { return Matcher::BoolMatches(N, R.IsNavigable()); }, LOCTEXT("TermNavigable", "Widget can be navigated to.")));

		auto IntValue = [](FName Name, Matcher::FMatcherFn Match, FText Desc, FName Rule = NAME_None)
		{
			FQueryCallableTerm Term;
			Term.Name = Name;
			Term.Fields = { Term.Name };
			Term.Description = MoveTemp(Desc);
			Term.Match = Match;
			Term.Params.Add(LiteralParam(TEXT("index"), EWidgetFinderQueryParamType::Int,
				LOCTEXT("ParamIntIndex", "Whole number, or * for any."), Rule));
			return Term;
		};

		RegisterQueryTermValue(IntValue(Field::Nth,
			[](const FRec& R, const FNode& N, const FGraph&)
			{
				if (N.Params.IsEmpty())
				{
					return false;
				}
				const FQueryIntValue* Int = N.Params[0].Value.TryGet<FQueryIntValue>();
				return Int != nullptr && (Int->bMatchAny || R.SiblingIndex == Int->Value);
			},
			LOCTEXT("TermNth", "Sibling index among all children."), QueryRule::GreaterThanOrEqualToZero));
		RegisterQueryTermValue(IntValue(Field::NthType,
			[](const FRec& R, const FNode& N, const FGraph&)
			{
				if (N.Params.IsEmpty())
				{
					return false;
				}
				const FQueryIntValue* Int = N.Params[0].Value.TryGet<FQueryIntValue>();
				return Int != nullptr && (Int->bMatchAny || R.TypeIndex == Int->Value);
			},
			LOCTEXT("TermNthType", "Index among same-type siblings."), QueryRule::GreaterThanOrEqualToZero));
		RegisterQueryTermValue(IntValue(Field::Depth,
			[](const FRec& R, const FNode& N, const FGraph&)
			{
				if (N.Params.IsEmpty())
				{
					return false;
				}
				const FQueryIntValue* Int = N.Params[0].Value.TryGet<FQueryIntValue>();
				return Int != nullptr && (Int->bMatchAny || R.Depth == Int->Value);
			},
			LOCTEXT("TermDepth", "Levels below the window root, which is 0."), QueryRule::GreaterThanOrEqualToZero));

		// Two required integer axes. Either may be `*` for any but neither may be omitted, so position(100) is
		// an error and position(100, *) matches any Y. Two Int params rather than a bespoke point kind, so
		// this reuses the comma-separated parsing every other term uses.
		auto PointValue = [](const TCHAR* Name, Matcher::FMatcherFn Match, FText Desc, FName Rule = NAME_None)
		{
			FQueryCallableTerm Term;
			Term.Name = Name;
			Term.Description = MoveTemp(Desc);
			Term.Match = Match;
			Term.Params.Add(LiteralParam(TEXT("x"), EWidgetFinderQueryParamType::Int,
				LOCTEXT("ParamPointX", "X axis: a whole number, or * for any."), Rule));
			Term.Params.Add(LiteralParam(TEXT("y"), EWidgetFinderQueryParamType::Int,
				LOCTEXT("ParamPointY", "Y axis: a whole number, or * for any."), Rule));
			return Term;
		};

		// position hit-tests the absolute rect, size matches each axis exactly, rounded to whole pixels. Only
		// size takes the zero floor: a negative coordinate is legitimate on a multi-monitor desktop.
		FQueryCallableTerm Position = PointValue(TEXT("position"),
			[](const FRec& R, const FNode& N, const FGraph&)
			{
				if (N.Params.Num() < 2)
				{
					return false;
				}
				const FQueryIntValue* X = N.Params[0].Value.TryGet<FQueryIntValue>();
				const FQueryIntValue* Y = N.Params[1].Value.TryGet<FQueryIntValue>();
				if (X == nullptr || Y == nullptr)
				{
					return false;
				}
				const bool bInX = X->bMatchAny || (R.PosX <= X->Value && X->Value <= R.PosX + R.AbsSizeX);
				const bool bInY = Y->bMatchAny || (R.PosY <= Y->Value && Y->Value <= R.PosY + R.AbsSizeY);
				return bInX && bInY;
			}, LOCTEXT("TermPosition", "Desktop-space pixel the widget's absolute rect contains."));
		Position.Fields = { Field::X, Field::Y, Field::AbsWidth, Field::AbsHeight };
		RegisterQueryTermValue(MoveTemp(Position));
		FQueryCallableTerm Size = PointValue(TEXT("size"),
			[](const FRec& R, const FNode& N, const FGraph&)
			{
				if (N.Params.Num() < 2)
				{
					return false;
				}
				const FQueryIntValue* X = N.Params[0].Value.TryGet<FQueryIntValue>();
				const FQueryIntValue* Y = N.Params[1].Value.TryGet<FQueryIntValue>();
				if (X == nullptr || Y == nullptr)
				{
					return false;
				}
				const bool bMatchX = X->bMatchAny || FMath::RoundToInt(R.SizeX) == X->Value;
				const bool bMatchY = Y->bMatchAny || FMath::RoundToInt(R.SizeY) == Y->Value;
				return bMatchX && bMatchY;
			}, LOCTEXT("TermSize", "Widget's local (unscaled) size."), QueryRule::GreaterThanOrEqualToZero);
		Size.Fields = { Field::LocalWidth, Field::LocalHeight };
		RegisterQueryTermValue(MoveTemp(Size));

		// --- Meta terms: stored trait values ---
		// Built by MakeMetaTerm, as the public RegisterMetaQueryTerm is, so a key another module registers is
		// shaped exactly like a built-in one. A non-empty separator marks an array-like field, which the
		// matcher then splits and matches per element.
		auto StringMeta = [](FName Name, FText Desc, const TCHAR* Separator = TEXT(""), TArray<FName> Aggregates = { Aggregate::Any })
		{
			FQueryCallableTerm Term = MakeMetaTerm(Name, MoveTemp(Desc), EWidgetFinderQueryParamType::String, Separator, NAME_None,
				TEXT("value"), LOCTEXT("ParamMetaString", "Text to match against the stored value; * for any, empty for an empty one."));
			Term.Aggregates = MoveTemp(Aggregates);
			return Term;
		};
		auto IntMeta = [](FName Name, FText Desc)
		{
			return MakeMetaTerm(Name, MoveTemp(Desc), EWidgetFinderQueryParamType::Int, TEXT(""), NAME_None,
				TEXT("value"), LOCTEXT("ParamMetaInt", "Whole number, or * for any."));
		};

		// A brush field an SLayeredImage stores once per layer, one term covering them all: the trailing layer
		// is optional and matches any by default, 0 being the widget's own image.
		auto BrushMeta = [](FName Name, FText Desc)
		{
			FQueryCallableTerm Term = MakeMetaTerm(Name, MoveTemp(Desc), EWidgetFinderQueryParamType::String,
				TEXT(""), NAME_None,
				TEXT("value"), LOCTEXT("ParamBrushValue", "Text to match against the stored value; * for any, empty for an empty one."));
			Term.Match = Matcher::IndexedMeta;

			FQueryParam Layer = LiteralParam(TEXT("layer"), EWidgetFinderQueryParamType::Int,
				LOCTEXT("ParamBrushLayer", "Which layer: 0 is the widget's own image, 1+ an overlay. Omitted or * matches any."),
				QueryRule::GreaterThanOrEqualToZero);
			Layer.bOptional = true;
			Term.Params.Add(MoveTemp(Layer));
			return Term;
		};

		// A material brush's textures, stored per layer as Parameter=Texture elements.
		// The texture comes first, being what a query knows and what `any` hands a member, then which parameter and which layer.
		auto BrushTextureMeta = [](FName Name, FText Desc)
		{
			FQueryCallableTerm Term = MakeMetaTerm(Name, MoveTemp(Desc), EWidgetFinderQueryParamType::String,
				Meta::MultiValueSeparator, NAME_None,
				TEXT("texture"), LOCTEXT("ParamBrushTexture", "Text to match against a texture; * for any."));
			Term.Match = Matcher::KeyedIndexedMeta;

			FQueryParam Parameter = LiteralParam(TEXT("parameter"), EWidgetFinderQueryParamType::String,
				LOCTEXT("ParamBrushTexParameter", "Material parameter holding the texture, e.g. Icon. Omitted or * matches any. Do not wrap it in [..]: a cooked build can return the name in another case."));
			Parameter.bOptional = true;
			Term.Params.Add(MoveTemp(Parameter));

			FQueryParam Layer = LiteralParam(TEXT("layer"), EWidgetFinderQueryParamType::Int,
				LOCTEXT("ParamBrushTexLayer", "Which layer: 0 is the widget's own image, 1+ an overlay. Omitted or * matches any."),
				QueryRule::GreaterThanOrEqualToZero);
			Layer.bOptional = true;
			Term.Params.Add(MoveTemp(Layer));
			return Term;
		};

		// Short aliases for the two text halves, typed often enough in queries to be worth it.
		FQueryCallableTerm DisplayTextTerm = StringMeta(Meta::DisplayText, LOCTEXT("TermDisplayText", "Displayed (localized) text of a text/editable widget, what a user reads on screen."));
		DisplayTextTerm.Aliases.Add(TEXT("dsptext"));
		DisplayTextTerm.Aggregates.Add(Aggregate::Text);
		RegisterQueryTermMeta(MoveTemp(DisplayTextTerm));
		FQueryCallableTerm SourceTextTerm = StringMeta(Meta::SourceText, LOCTEXT("TermSourceText", "Authored source string of a text/editable widget, unchanged by the active culture. In a field whose text is bound, the bound value and not what is being typed. A password field has only its mask."));
		SourceTextTerm.Aliases.Add(TEXT("srctext"));
		SourceTextTerm.Aggregates.Add(Aggregate::Text);
		RegisterQueryTermMeta(MoveTemp(SourceTextTerm));
		RegisterQueryTermMeta(StringMeta(Meta::Color, LOCTEXT("TermColor", "Foreground/content color.")));
		RegisterQueryTermMeta(BrushMeta(Meta::Tint, LOCTEXT("TermTint", "Brush tint color (e.g. #FFFFFFFF).")));
		RegisterQueryTermMeta(BrushMeta(Meta::BrushName, LOCTEXT("TermBrushName", "Short brush/resource name.")));
		RegisterQueryTermMeta(BrushMeta(Meta::BrushPath, LOCTEXT("TermBrushPath", "Full brush/resource path.")));
		RegisterQueryTermMeta(BrushMeta(Meta::StyleName, LOCTEXT("TermStyleName", "Style key the brush was registered under.")));
		RegisterQueryTermMeta(BrushMeta(Meta::StyleSetName, LOCTEXT("TermStyleSetName", "Style set the brush came from.")));
		RegisterQueryTermMeta(BrushMeta(Meta::StyleType, LOCTEXT("TermStyleType", "Widget style the brush lives inside (e.g. ButtonStyle).")));

		// What a material brush draws with. A texture brush needs neither: brushname is the texture.
		RegisterQueryTermMeta(BrushMeta(Meta::BrushMatAssetName,
			LOCTEXT("TermBrushMatAssetName", "Material asset a material brush uses, the one behind a dynamic instance (brushname then being a per-widget MID_ name).")));
		RegisterQueryTermMeta(BrushMeta(Meta::BrushMatAssetPath, LOCTEXT("TermBrushMatAssetPath", "Full path of the material asset a material brush uses.")));
		RegisterQueryTermMeta(BrushTextureMeta(Meta::BrushMatTexName,
			LOCTEXT("TermBrushMatTexName", "Texture a material brush draws with, which is what tells icons sharing one material apart: brushmattexname(*Gear*). The field returns Parameter=Texture pairs, e.g. Icon=T_Icon_Gear, with a backslash before a =, | or \\ that is part of a name.")));
		RegisterQueryTermMeta(BrushTextureMeta(Meta::BrushMatTexPath,
			LOCTEXT("TermBrushMatTexPath", "Full path of a texture a material brush draws with. The field returns Parameter=Path pairs, escaped as brushmattexname is.")));
		RegisterQueryTermMeta(StringMeta(Meta::Tag, LOCTEXT("TermTag", "Tag(s) on the widget, from FTagMetaData or the Slate .Tag() argument; matches per tag."), Meta::MultiValueSeparator));
		RegisterQueryTermMeta(StringMeta(Meta::IsA, LOCTEXT("TermIsA", "Any type in the widget's class hierarchy; matches per type."), Meta::MultiValueSeparator));
		RegisterQueryTermMeta(StringMeta(Meta::TooltipType,
			LOCTEXT("TermTooltipType", "Tooltip content widget type (present when a widget has a tooltip; e.g. STextBlock for plain text).")));
		RegisterQueryTermMeta(StringMeta(Meta::TooltipText,
			LOCTEXT("TermTooltipText", "Plain tooltip text (present only for simple text tooltips; rich tooltips expose only tooltiptype).")));
		RegisterQueryTermMeta(IntMeta(Meta::RowCount, LOCTEXT("TermRowCount", "Rows generated by a list/tree/tile view.")));
		RegisterQueryTermMeta(IntMeta(Meta::LayerNum,
			LOCTEXT("TermLayerNum", "Layer count of an SLayeredImage, counting its base image, so layernum(3) has layers 0, 1 and 2.")));

		RegisterQueryTermMeta(MakeMetaTerm(Meta::Pressed,
			LOCTEXT("TermPressed", "Button pressed state (true/false)."),
			EWidgetFinderQueryParamType::Bool, TEXT(""), NAME_None,
			TEXT("state"), LOCTEXT("ParamPressedState", "true, false, or * for either.")));

		// On top-level windows only, so windowactive(*) or windowregular(true) lists them. Kept out of `any`:
		// a bare word such as "menu" or "true" is not a search for windows.
		auto WindowFlagMeta = [](FName Name, FText Desc)
		{
			FQueryCallableTerm Term = MakeMetaTerm(Name, MoveTemp(Desc), EWidgetFinderQueryParamType::Bool, TEXT(""), NAME_None,
				TEXT("state"), LOCTEXT("ParamWindowFlagState", "true, false, or * for either."));
			Term.Aggregates.Reset();
			return Term;
		};
		RegisterQueryTermMeta(WindowFlagMeta(Meta::WindowActive,
			LOCTEXT("TermWindowActive", "Set on top-level desktop windows only: true on the one regular window the user is working in, false on the others. A menu or drop-down holding the focus counts for the window it was opened from (focused(true) finds the widget inside the menu), and a widget shown in the world for the window showing it. False on all of them while another application is in front or that window is minimized. windowactive(*) lists every top-level window (ask for windowtitle, x, y, abswidth, absheight). under(windowactive(true)) finds the widgets inside the active window. Not the same as focused, which is the single widget inside a window that has keyboard focus.")));
		RegisterQueryTermMeta(WindowFlagMeta(Meta::WindowRegular,
			LOCTEXT("TermWindowRegular", "Set on top-level windows only: true for a window a user would call a window (main window, floating tab, dialog), false for a transient one (menu, drop-down or other popup, tooltip, cursor decorator). windowregular(true) lists the real windows. Use it instead of windowtype for that: a popup can have the Normal windowtype.")));
		RegisterQueryTermMeta(StringMeta(Meta::WindowType,
			LOCTEXT("TermWindowType", "Set on top-level windows only: the kind Slate created it as, one of Normal, Menu, ToolTip, Notification or CursorDecorator. Tells a tooltip from a menu or a notification. To tell real windows from transient ones use windowregular."),
			TEXT(""), /*Aggregates*/ {}));

		// checked is a restricted token set, and its rule is the single source for both the validation, so a
		// typo is a clear error rather than a silent non-match, and the usage signature.
		RegisterQueryTermMeta(MakeMetaTerm(Meta::Checked,
			LOCTEXT("TermChecked", "Checkbox state: checked, unchecked, or undetermined."),
			EWidgetFinderQueryParamType::String, TEXT(""), QueryRule::CheckBoxState,
			TEXT("state"), LOCTEXT("ParamCheckState", "checked, unchecked, undetermined, or * for any.")));

		// UMG identity, empty for widgets UMG did not build and in a Shipping game, where UMG attaches no metadata.
		// An editor keeps the metadata, Shipping or not.
		// Only umgname and umgclassname are members of `any`. The others hold a value many widgets share (a path,
		// a class list, the declaring Widget Blueprint): a bare word such as *Tree*, an owner's class or a Widget
		// Blueprint's name would match whole subtrees through them.
		RegisterQueryTermMeta(StringMeta(Meta::UMGName, LOCTEXT("TermUMGName", "Name the widget has in its Widget Blueprint's hierarchy. Empty on the Slate widgets a UMG widget builds inside itself: innermost(and(has(ref(q_12)), umgname(*))) finds the UMG widget that owns one.")));
		RegisterQueryTermMeta(StringMeta(Meta::UMGClassName, LOCTEXT("TermUMGClassName", "UMG class of the widget, e.g. Image, or W_ItemTag_C for a user widget. under(umgclassname(W_ItemTag_C)) finds everything inside one, and and(has(ref(q_12)), umgisa(UserWidget)) lists the user widgets a widget is displayed in, up to the root layout.")));
		RegisterQueryTermMeta(StringMeta(Meta::UMGClassPath, LOCTEXT("TermUMGClassPath", "Full path of the widget's UMG class, e.g. /Script/UMG.Image."), TEXT(""), /*Aggregates*/ {}));
		RegisterQueryTermMeta(StringMeta(Meta::UMGSrcObjPath, LOCTEXT("TermUMGSrcObjPath", "Object path of the UWidget instance behind the widget, as logs print it. Transient, so glob it. Object property tools take it as {\"refPath\": path} to read or write the UWidget. The names between each .WidgetTree_0. are the user widgets that own it, outermost first, and umgisin gives their classes."), TEXT(""), /*Aggregates*/ {}));
		RegisterQueryTermMeta(StringMeta(Meta::UMGIsA, LOCTEXT("TermUMGIsA", "Any class in the widget's UMG class hierarchy, up to Widget, e.g. W_ItemTag_C | UserWidget | Widget; matches per class. umgisa(UserWidget) finds every user widget and umgisa(TextBlock) text blocks of any subclass, where umgclassname matches the exact class only."), Meta::MultiValueSeparator, /*Aggregates*/ {}));
		RegisterQueryTermMeta(StringMeta(Meta::UMGIsIn, LOCTEXT("TermUMGIsIn", "Classes of the user widgets that own the widget, outermost first, e.g. W_Inventory_C | W_ItemTag_C; matches per class. Ownership, where under(umgclassname(...)) follows what is on screen."), Meta::MultiValueSeparator, /*Aggregates*/ {}));
		RegisterQueryTermMeta(StringMeta(Meta::UMGAssetName, LOCTEXT("TermUMGAssetName", "Widget Blueprint that declares the widget, e.g. W_ItemTag. Shared by every widget of that Widget Blueprint."), TEXT(""), /*Aggregates*/ {}));
		RegisterQueryTermMeta(StringMeta(Meta::UMGAssetPath, LOCTEXT("TermUMGAssetPath", "Full path of the declaring Widget Blueprint."), TEXT(""), /*Aggregates*/ {}));

		// --- Aggregate: `text`, the term a human reaches for first ---
		// Searches both values of a widget's text, so the natural query works whichever culture is active
		// and whether the author typed what they read on screen or what is in the source.
		// displaytext and sourcetext narrow to one value when the distinction matters.
		{
			FQueryAggregateTerm Text;
			Text.Name = Aggregate::Text;
			Text.Description = LOCTEXT("TermText", "Text of a text/editable widget, matching either the displayed (localized) string or the authored source string. Use displaytext or sourcetext to match one alone.");
			Text.Params.Add(LiteralParam(TEXT("value"), EWidgetFinderQueryParamType::String,
				LOCTEXT("ParamTextValue", "Text to match against the displayed or the source string.")));
			// displaytext and sourcetext name it.
			RegisterQueryTermAggregate(MoveTemp(Text));
		}

		// --- Aggregate: `any`, also the default when no function name is given ---
		{
			FQueryAggregateTerm Any;
			Any.Name = Aggregate::Any;
			Any.Description = LOCTEXT("TermAny", "Match text across a widget's type, name, and meta values. Of the UMG identity, only umgname and umgclassname: name the other umg terms to search paths, class lists and the declaring Widget Blueprint.");
			Any.Params.Add(LiteralParam(TEXT("value"), EWidgetFinderQueryParamType::String,
				LOCTEXT("ParamAnyValue", "Text to match against any string field.")));
			// type, name and the meta terms name it, each meta term doing so unless it was taken out.
			// One registered later, by another module, joins as it registers.
			RegisterQueryTermAggregate(MoveTemp(Any));
		}

		// --- Combinators ---
		auto Combinator = [](const TCHAR* Name, Matcher::FMatcherFn Match, FText Desc)
		{
			FQueryCallableTerm Term;
			Term.Name = Name;
			Term.Description = MoveTemp(Desc);
			Term.Match = Match;
			Term.Params.Add(QueryParam(TEXT("query"), /*bVariadic*/ true,
				LOCTEXT("ParamCombinatorQuery", "One or more sub-queries.")));
			return Term;
		};
		RegisterQueryTermCombinator(Combinator(TEXT("and"), &Matcher::And, LOCTEXT("TermAnd", "All sub-queries match.")));
		RegisterQueryTermCombinator(Combinator(TEXT("or"), &Matcher::Or, LOCTEXT("TermOr", "Any sub-query matches.")));
		RegisterQueryTermCombinator(Combinator(TEXT("not"), &Matcher::Not, LOCTEXT("TermNot", "The (combined) sub-query does not match.")));

		// --- Relationships ---
		// CountParam names the optional offset along the axis, or is null for a term that has no axis to
		// travel. Omitting it, or passing *, means the whole axis; a number means exactly that far.
		auto Relationship = [](const TCHAR* Name, ERelationKind Relation, FText Desc,
			const TCHAR* CountParam, FText CountDesc, TArray<FName> Aliases = {})
		{
			FQueryRelationshipTerm Term;
			Term.Name = Name;
			Term.Aliases = MoveTemp(Aliases);
			Term.Description = MoveTemp(Desc);
			Term.Relation = Relation;
			Term.Params.Add(QueryParam(TEXT("query"), /*bVariadic*/ true,
				LOCTEXT("ParamRelQuery", "Sub-query the related widget must match.")));
			if (CountParam != nullptr)
			{
				FQueryParam Count = LiteralParam(CountParam, EWidgetFinderQueryParamType::Int,
					MoveTemp(CountDesc), QueryRule::GreaterThanZero);
				Count.bOptional = true;
				Term.Params.Add(MoveTemp(Count));
			}
			return Term;
		};
		const FText DepthDesc = LOCTEXT("ParamRelDepth", "Exactly this many levels away, or * for any depth.");
		const FText StepDesc = LOCTEXT("ParamRelStep", "Exactly this many sibling positions away, or * for all of them.");
		RegisterQueryTermRelationship(Relationship(TEXT("has"), ERelationKind::Descendant,
			LOCTEXT("TermHas", "A descendant matches, or the widget exactly depth levels below (1 = a direct child)."),
			TEXT("depth"), DepthDesc, { TEXT("contains"), TEXT("descendant") }));
		RegisterQueryTermRelationship(Relationship(TEXT("under"), ERelationKind::Ancestor,
			LOCTEXT("TermUnder", "Nested inside a match, or exactly depth levels below one (1 = its immediate parent)."),
			TEXT("depth"), DepthDesc, { TEXT("ancestor") }));
		RegisterQueryTermRelationship(Relationship(TEXT("innermost"), ERelationKind::Innermost,
			LOCTEXT("TermInnermost", "Matches the sub-query while no descendant does: the deepest of a nested stack."),
			nullptr, FText::GetEmpty()));
		RegisterQueryTermRelationship(Relationship(TEXT("outermost"), ERelationKind::Outermost,
			LOCTEXT("TermOutermost", "Matches the sub-query while no ancestor does: the topmost of a nested stack."),
			nullptr, FText::GetEmpty()));
		RegisterQueryTermRelationship(Relationship(TEXT("next"), ERelationKind::Next,
			LOCTEXT("TermNext", "Every following sibling of a match, or the one exactly step positions after."),
			TEXT("step"), StepDesc, { TEXT("following") }));
		RegisterQueryTermRelationship(Relationship(TEXT("prev"), ERelationKind::Prev,
			LOCTEXT("TermPrev", "Every preceding sibling of a match, or the one exactly step positions before."),
			TEXT("step"), StepDesc, { TEXT("previous"), TEXT("preceding") }));
		RegisterQueryTermRelationship(Relationship(TEXT("sibling"), ERelationKind::Sibling,
			LOCTEXT("TermSibling", "Any other child of the same parent, so next and prev together."),
			nullptr, FText::GetEmpty(), { TEXT("siblings") }));

		// --- Selector ---
		{
			FQueryCallableTerm Sel;
			Sel.Name = TEXT("sel");
			Sel.Description = LOCTEXT("TermSel", "Embed a selector path, e.g. sel(//text(Save)).");
			FQueryParam PathParam;
			PathParam.Name = TEXT("path");
			PathParam.Type = EWidgetFinderQueryParamType::Path;
			PathParam.Description = LOCTEXT("ParamSelPath", "A /, // selector path.");
			Sel.Params.Add(MoveTemp(PathParam));
			RegisterQueryTermSelector(MoveTemp(Sel));
		}
	}
}

#undef LOCTEXT_NAMESPACE
