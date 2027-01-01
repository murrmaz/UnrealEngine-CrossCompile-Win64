// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Linq;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Tokenizer;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;

namespace EpicGames.UHT.Parsers
{
	/** 
	 *	AdvancedDisplay can be used in two ways:
	 *	1. 'AdvancedDisplay = "3"' - the number tells how many parameters (from beginning) should NOT BE marked
	 *	2. 'AdvancedDisplay = "AttachPointName, Location, LocationType"' - list the parameters, that should BE marked
	 */
	struct UhtAdvancedDisplayParameterHandler
	{
		private readonly UhtMetaData _metaData;
		private readonly string[]? _parameterNames;
		private readonly int _numberLeaveUnmarked;
		private readonly bool _bUseNumber;
		private int _alreadyLeft;

		public UhtAdvancedDisplayParameterHandler(UhtMetaData metaData)
		{
			_metaData = metaData;
			_parameterNames = null;
			_numberLeaveUnmarked = -1;
			_alreadyLeft = 0;
			_bUseNumber = false;

			if (_metaData.TryGetValue(UhtNames.AdvancedDisplay, out string? foundString))
			{
				_parameterNames = foundString.ToString().Split(',', StringSplitOptions.RemoveEmptyEntries);
				for (int index = 0, endIndex = _parameterNames.Length; index < endIndex; ++index)
				{
					_parameterNames[index] = _parameterNames[index].Trim();
				}
				if (_parameterNames.Length == 1)
				{
					_bUseNumber = Int32.TryParse(_parameterNames[0], out _numberLeaveUnmarked);
				}
			}
		}

		/** 
		 * return if given parameter should be marked as Advance View, 
		 * the function should be called only once for any parameter
		 */
		public bool ShouldMarkParameter(StringView parameterName)
		{
			if (_bUseNumber)
			{
				if (_numberLeaveUnmarked < 0)
				{
					return false;
				}
				if (_alreadyLeft < _numberLeaveUnmarked)
				{
					++_alreadyLeft;
					return false;
				}
				return true;
			}

			if (_parameterNames == null)
			{
				return false;
			}

			foreach (string element in _parameterNames)
			{
				if (parameterName.Span.Equals(element, StringComparison.OrdinalIgnoreCase))
				{
					return true;
				}
			}
			return false;
		}

		/** return if more parameters can be marked */
		public readonly bool CanMarkMore()
		{
			return _bUseNumber ? _numberLeaveUnmarked > 0 : (_parameterNames != null && _parameterNames.Length > 0);
		}
	}

	/// <summary>
	/// UFUNCTION parser
	/// </summary>
	[UnrealHeaderTool]
	public static class UhtFunctionParser
	{
		#region Keywords
		[UhtKeyword(Extends = UhtTableNames.Global)]
		[UhtKeyword(Extends = UhtTableNames.Class)]
		[SuppressMessage("CodeQuality", "IDE0051:Remove unused private members", Justification = "Attribute accessed method")]
		[SuppressMessage("Style", "IDE0060:Remove unused parameter", Justification = "Attribute accessed method")]
		private static UhtParseResult UDELEGATEKeyword(UhtParsingScope topScope, UhtParsingScope actionScope, ref UhtToken token)
		{
			return ParseUDelegate(topScope, token, true);
		}

		[UhtKeyword(Extends = UhtTableNames.Class)]
		[UhtKeyword(Extends = UhtTableNames.Interface)]
		[UhtKeyword(Extends = UhtTableNames.NativeInterface)]
		[UhtKeyword(Extends = UhtTableNames.VModule)]
		[UhtKeyword(Extends = UhtTableNames.Partial)]
		[SuppressMessage("CodeQuality", "IDE0051:Remove unused private members", Justification = "Attribute accessed method")]
		[SuppressMessage("Style", "IDE0060:Remove unused parameter", Justification = "Attribute accessed method")]
		private static UhtParseResult UFUNCTIONKeyword(UhtParsingScope topScope, UhtParsingScope actionScope, ref UhtToken token)
		{
			return ParseUFunction(topScope, token);
		}

		[UhtKeywordCatchAll(Extends = UhtTableNames.Global)]
		[SuppressMessage("CodeQuality", "IDE0051:Remove unused private members", Justification = "Attribute accessed method")]
		private static UhtParseResult ParseCatchAllKeyword(UhtParsingScope topScope, ref UhtToken token)
		{
			if (topScope.HeaderParser.NamespaceDepth == 1 && IsValidateDelegateDeclaration(token))
			{
				return ParseUDelegate(topScope, token, false);
			}
			return UhtParseResult.Unhandled;
		}
		#endregion

		private static UhtParseResult ParseUDelegate(UhtParsingScope parentScope, UhtToken token, bool hasSpecifiers)
		{
			UhtFunction function = new(parentScope.HeaderFile, parentScope.HeaderParser.GetNamespace(), parentScope.ScopeType, token.InputLine);

			{
				using UhtParsingScope topScope = new(parentScope, function, parentScope.Session.GetKeywordTable(UhtTableNames.Function), UhtAccessSpecifier.Public);
				const string ScopeName = "delegate declaration";

				{
					using UhtMessageContext tokenContext = new(ScopeName);
					topScope.AddModuleRelativePathToMetaData();

					UhtSpecifierContext specifierContext = new(topScope, topScope.TokenReader, function.MetaData);
					UhtSpecifierParser specifiers = UhtSpecifierParser.GetThreadInstance(topScope.TokenReader, specifierContext, ScopeName, parentScope.Session.GetSpecifierTable(UhtTableNames.Function));

					UhtCompilerDirective compilerDirective = topScope.HeaderParser.GetCurrentCompositeCompilerDirective();
					if ((compilerDirective & UhtCompilerDirective.WithEditor) != 0)
					{
						function.FunctionFlags |= EFunctionFlags.EditorOnly;
						function.DefineScope |= UhtDefineScope.Editor;
					}
					function.DefineScope |= (compilerDirective & ~(UhtCompilerDirective.WithEditorOnlyData | UhtCompilerDirective.WithEditor)).GetDefaultDefineScopes();

					// If this is a UDELEGATE, parse the specifiers
					StringView delegateMacro = new();
					if (hasSpecifiers)
					{
						specifiers.ParseSpecifiers();
						specifiers.ParseDeferred();
						FinalizeFunctionSpecifiers(function);

						UhtToken macroToken = topScope.TokenReader.GetToken();
						if (!IsValidateDelegateDeclaration(macroToken))
						{
							throw new UhtTokenException(topScope.TokenReader, macroToken, "delegate macro");
						}
						delegateMacro = macroToken.Value;
					}
					else
					{
						delegateMacro = token.Value;
					}

					// Break the delegate declaration macro down into parts
					bool hasReturnValue = delegateMacro.Span.Contains("_RetVal".AsSpan(), StringComparison.Ordinal);
					bool declaredConst = delegateMacro.Span.Contains("_Const".AsSpan(), StringComparison.Ordinal);
					bool isMulticast = delegateMacro.Span.Contains("_MULTICAST".AsSpan(), StringComparison.Ordinal);
					bool isSparse = delegateMacro.Span.Contains("_SPARSE".AsSpan(), StringComparison.Ordinal);

					// Determine the parameter count
					int foundParamIndex = topScope.Session.Config!.FindDelegateParameterCount(delegateMacro);

					// Try reconstructing the string to make sure it matches our expectations
					string expectedOriginalString = String.Format("DECLARE_DYNAMIC{0}{1}_DELEGATE{2}{3}{4}",
						isMulticast ? "_MULTICAST" : "",
						isSparse ? "_SPARSE" : "",
						hasReturnValue ? "_RetVal" : "",
						topScope.Session.Config!.GetDelegateParameterCountString(foundParamIndex),
						declaredConst ? "_Const" : "");
					if (delegateMacro != expectedOriginalString)
					{
						throw new UhtException(topScope.TokenReader, $"Unable to parse delegate declaration; expected '{expectedOriginalString}' but found '{delegateMacro}'.");
					}

					// Multi-cast delegate function signatures are not allowed to have a return value
					if (hasReturnValue && isMulticast)
					{
						throw new UhtException(topScope.TokenReader, "Multi-cast delegates function signatures must not return a value");
					}

					// Delegate signature
					function.FunctionType = isSparse ? UhtFunctionType.SparseDelegate : UhtFunctionType.Delegate;
					function.FunctionFlags |= EFunctionFlags.Public | EFunctionFlags.Delegate;
					if (isMulticast)
					{
						function.FunctionFlags |= EFunctionFlags.MulticastDelegate;
					}

					// Now parse the macro body
					topScope.TokenReader.Require('(');

					// Parse the return type
					UhtProperty? returnValueProperty = null;
					if (hasReturnValue)
					{
						UhtPropertyParser.ParseTopLevel(new(topScope), EPropertyFlags.None,
							function.GetPropertyParseOptions(), UhtPropertyCategory.Return,
							(UhtPropertyParseArgs args, UhtProperty property, ref UhtToken nameToken) =>
							{
								property.PropertyFlags |= EPropertyFlags.Parm | EPropertyFlags.OutParm | EPropertyFlags.ReturnParm;
								returnValueProperty = property;
							});
						topScope.TokenReader.Require(',');
					}

					// Skip white spaces to get InputPos exactly on beginning of function name.
					topScope.TokenReader.SkipWhitespaceAndComments();

					// Get the delegate name
					UhtToken funcNameToken = topScope.TokenReader.GetIdentifier("name");
					function.SourceName = funcNameToken.Value.ToString();

					// If this is a delegate function then go ahead and mangle the name so we don't collide with
					// actual functions or properties
					{
						//@TODO: UCREMOVAL: Eventually this mangling shouldn't occur

						// Remove the leading F
						if (function.SourceName[0] != 'F')
						{
							topScope.TokenReader.LogError("Delegate type declarations must start with F");
						}
						function.StrippedFunctionName = function.SourceName[1..];
						function.EngineName = $"{function.StrippedFunctionName}{UhtFunction.GeneratedDelegateSignatureSuffix}";
					}

					SetFunctionNames(function);
					AddFunction(function);

					// determine whether this function should be 'const'
					if (declaredConst)
					{
						function.FunctionFlags |= EFunctionFlags.Const;
						function.FunctionExportFlags |= UhtFunctionExportFlags.DeclaredConst;
					}

					if (isSparse)
					{
						topScope.TokenReader.Require(',');
						UhtToken name = topScope.TokenReader.GetIdentifier("OwningClass specifier");
						UhtEngineNameParts parts = UhtUtilities.GetEngineNameParts(name.Value);
						function.SparseOwningClassName = parts.EngineName.ToString();
						topScope.TokenReader.Require(',');
						function.SparseDelegateName = topScope.TokenReader.GetIdentifier("delegate name").Value.ToString();
					}

					// Get parameter list.
					if (foundParamIndex >= 0)
					{
						topScope.TokenReader.Require(',');

						ParseParameterList(function, new(topScope), function.GetPropertyParseOptions() | UhtPropertyParseOptions.CommaSeparatedName);
					}
					else
					{
						// Require the closing paren even with no parameter list
						topScope.TokenReader.Require(')');
					}

					// Add back in the return value
					if (returnValueProperty != null)
					{
						topScope.ScopeType.AddChild(returnValueProperty);
					}

					// Verify the number of parameters (FoundParamIndex = -1 means zero parameters, 0 means one, ...)
					int expectedProperties = foundParamIndex + 1 + (hasReturnValue ? 1 : 0);
					int propertiesCount = function.Properties.Count;
					if (propertiesCount != expectedProperties)
					{
						throw new UhtException(topScope.TokenReader, $"Expected {expectedProperties} parameters but found {propertiesCount} parameters");
					}

					// The macro line must be set here
					function.MacroLineNumber = topScope.TokenReader.InputLine;

					// Try parsing metadata for the function
					specifiers.ParseFieldMetaData();

					topScope.AddFormattedCommentsAsTooltipMetaData();

					// Consume a semicolon, it's not required for the delegate macro since it contains one internally
					topScope.TokenReader.Require(';');
				}
				return UhtParseResult.Handled;
			}
		}

		private static UhtParseResult ParseUFunction(UhtParsingScope parentScope, UhtToken token)
		{
			UhtFunction function = new(parentScope.HeaderFile, parentScope.HeaderParser.GetNamespace(), parentScope.ScopeType, token.InputLine);

			{
				using UhtParsingScope topScope = new(parentScope, function, parentScope.Session.GetKeywordTable(UhtTableNames.Function), UhtAccessSpecifier.Public);
				UhtParsingScope outerClassScope = topScope.CurrentClassScope;

				// Get the outer class - either directly or from partial's owner class
				UhtClass? outerClass = outerClassScope.ScopeType as UhtClass;

				// If we're not in a class or partial, that's an error
				// NOTE: We can't set the outerClass based on the partial since the partial's OwnerClass has yet to be set.
				if (outerClass == null && outerClassScope.ScopeType is not UhtPartial)
				{
					throw new UhtException(function, "UFUNCTIONs must be declared in a class or partial");
				}

				string scopeName = "function";

				{
					using UhtMessageContext tokenContext = new(scopeName);
					topScope.AddModuleRelativePathToMetaData();

					UhtSpecifierContext specifierContext = new(topScope, topScope.TokenReader, function.MetaData);
					UhtSpecifierParser specifierParser = UhtSpecifierParser.GetThreadInstance(topScope.TokenReader, specifierContext, scopeName, parentScope.Session.GetSpecifierTable(UhtTableNames.Function));
					specifierParser.ParseSpecifiers();

					// Only check native class flag if we have a resolved outer class (not an partial during parsing)
					if (outerClass != null && !outerClass.ClassFlags.HasAnyFlags(EClassFlags.Native))
					{
						throw new UhtException(function, "Should only be here for native classes!");
					}

					function.MacroLineNumber = topScope.TokenReader.InputLine;
					function.FunctionFlags |= EFunctionFlags.Native;

					bool automaticallyFinal = true;
					switch (outerClassScope.AccessSpecifier)
					{
						case UhtAccessSpecifier.Public:
							function.FunctionFlags |= EFunctionFlags.Public;
							break;

						case UhtAccessSpecifier.Protected:
							function.FunctionFlags |= EFunctionFlags.Protected;
							break;

						case UhtAccessSpecifier.Private:
							function.FunctionFlags |= EFunctionFlags.Private | EFunctionFlags.Final;

							// This is automatically final as well, but in a different way and for a different reason
							automaticallyFinal = false;
							break;
					}

					topScope.TokenReader.OptionalAttributes(false);

					if (topScope.TokenReader.TryOptional("static"))
					{
						function.FunctionFlags |= EFunctionFlags.Static;
						function.FunctionExportFlags |= UhtFunctionExportFlags.CppStatic;
					}

					if (function.MetaData.ContainsKey(UhtNames.CppFromBpEvent))
					{
						function.FunctionFlags |= EFunctionFlags.Event;
					}

					UhtCompilerDirective compilerDirective = topScope.HeaderParser.GetCurrentCompositeCompilerDirective();
					if ((compilerDirective & UhtCompilerDirective.WithEditor) != 0)
					{
						function.FunctionFlags |= EFunctionFlags.EditorOnly;
						function.DefineScope |= UhtDefineScope.Editor;
					}
					else if ((compilerDirective & UhtCompilerDirective.WithEditorOnlyData) != 0)
					{
						function.FunctionFlags |= EFunctionFlags.EditorOnly;
						function.DefineScope |= UhtDefineScope.EditorOnlyData;
					}
					function.DefineScope |= (compilerDirective & ~(UhtCompilerDirective.WithEditorOnlyData | UhtCompilerDirective.WithEditor)).GetDefaultDefineScopes();

					specifierParser.ParseDeferred();
					FinalizeFunctionSpecifiers(function);

					if (function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.CustomThunk) && !function.MetaData.ContainsKey(UhtNames.CustomThunk))
					{
						function.MetaData.Add(UhtNames.CustomThunk, true);
					}

					if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.Net))
					{
						// Network replicated functions are always events, and are only final if sealed
						scopeName = "event";
						tokenContext.Reset(scopeName);
						automaticallyFinal = false;
					}

					if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.BlueprintEvent))
					{
						scopeName = function.FunctionFlags.HasAnyFlags(EFunctionFlags.Native) ? "BlueprintNativeEvent" : "BlueprintImplementableEvent";
						tokenContext.Reset(scopeName);
						automaticallyFinal = false;
					}

					// Record the tokens so we can detect this function as a declaration later (i.e. RPC)
					{
						using UhtTokenRecorder tokenRecorder = new(parentScope, function);

						if (topScope.TokenReader.TryOptional("virtual"))
						{
							function.FunctionExportFlags |= UhtFunctionExportFlags.Virtual;
						}

						bool internalOnly = function.MetaData.GetBoolean(UhtNames.BlueprintInternalUseOnly);

						// Peek ahead to look for a CORE_API style DLL import/export token if present
						if (topScope.TokenReader.TryOptionalAPIMacro(out UhtToken apiMacroToken))
						{
							//@TODO: Validate the module name for RequiredAPIMacroIfPresent
							function.FunctionFlags |= EFunctionFlags.RequiredAPI;
							function.FunctionExportFlags |= UhtFunctionExportFlags.RequiredAPI;
						}

						// Look for static again, in case there was an ENGINE_API token first
						if (apiMacroToken && topScope.TokenReader.TryOptional("static"))
						{
							topScope.TokenReader.LogError($"Unexpected API macro '{apiMacroToken.Value}'. Did you mean to put '{apiMacroToken.Value}' after the static keyword?");
						}

						// Look for virtual again, in case there was an ENGINE_API token first
						if (topScope.TokenReader.TryOptional("virtual"))
						{
							function.FunctionExportFlags |= UhtFunctionExportFlags.Virtual;
						}

						// If virtual, remove the implicit final, the user can still specifying an explicit final at the end of the declaration
						if (function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.Virtual))
						{
							automaticallyFinal = false;
						}

						// Handle the initial implicit/explicit final
						// A user can still specify an explicit final after the parameter list as well.
						if (automaticallyFinal || function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.SealedEvent))
						{
							function.FunctionFlags |= EFunctionFlags.Final;
							function.FunctionExportFlags |= UhtFunctionExportFlags.Final | UhtFunctionExportFlags.AutoFinal;
						}

						// Get return type.  C++ style functions always have a return value type, even if it's void
						UhtToken funcNameToken = new();
						UhtProperty? returnValueProperty = null;
						bool firstArgIsReturnValue = false;
						if (function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseCallable))
						{
							if (topScope.TokenReader.TryOptional("FVerseResult"))
							{
								firstArgIsReturnValue = true;
								function.FunctionExportFlags |= UhtFunctionExportFlags.VerseSuspends;
								funcNameToken = topScope.TokenReader.GetIdentifier();
							}
						}
						if (!firstArgIsReturnValue)
						{
							UhtPropertyParser.ParseTopLevel(new(topScope), EPropertyFlags.None,
								function.GetPropertyParseOptions() | UhtPropertyParseOptions.FunctionNameIncluded, UhtPropertyCategory.Return, 
								(UhtPropertyParseArgs args, UhtProperty property, ref UhtToken nameToken) =>
								{
									property.PropertyFlags |= EPropertyFlags.Parm | EPropertyFlags.OutParm | EPropertyFlags.ReturnParm;
									funcNameToken = nameToken;
									if (property is not UhtVoidProperty)
									{
										returnValueProperty = property;
									}
									if (property.PropertyExportFlags.HasAnyFlags(UhtPropertyExportFlags.TVerseTask))
									{
										function.FunctionExportFlags |= UhtFunctionExportFlags.VerseSuspends;
									}
								});
						}

						if (funcNameToken.Value.Length == 0)
						{
							throw new UhtException(topScope.TokenReader, "expected return value and function name");
						}

						// Get function or operator name.
						function.SourceName = funcNameToken.Value.ToString();

						// Special processing for verse functions
						if (function.IsVerseField)
						{

							// If no verse name has been supplied, use the source name
							if (String.IsNullOrEmpty(function.VerseName))
							{

								// If this is an operator, we need to decode the name
								if (function.SourceName.StartsWith("operator_U", StringComparison.Ordinal))
								{
									StringBuilder builder = new();
									builder.AppendDecodedVerseName(function.SourceName);
									function.VerseName = builder.ToString();
								}
								else
								{
									function.VerseName = function.SourceName;
								}
							}

							// Detect the type of operator
							if (function.VerseName.StartsWith("operator'", StringComparison.Ordinal))
							{
								if (function.VerseName.Length > 9 && function.VerseName[9] == '.')
								{
									function.FunctionExportFlags |= UhtFunctionExportFlags.VerseExtensionMethod;
								}
								else
								{
									function.FunctionExportFlags |= UhtFunctionExportFlags.VerseOperator;
								}
							}
						}

						scopeName = $"{scopeName} '{function.SourceName}'";
						tokenContext.Reset(scopeName);

						topScope.TokenReader.Require('(');

						SetFunctionNames(function);
						AddFunction(function);

						// Consume the context separately so it does not become a reflected parameter.
						bool parsedDecidesContext = false;
						if (function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseCallable) && topScope.TokenReader.TryOptional("FDecidesContext"))
						{
							if (!function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseDecides))
							{
								topScope.TokenReader.LogError("FDecidesContext parameter is only allowed on verse_callable functions with the decides effect");
							}
							else
							{
								function.FunctionExportFlags |= UhtFunctionExportFlags.VerseHasDecidesContext;
							}
							topScope.TokenReader.TryOptionalIdentifier();
							parsedDecidesContext = true;
						}

						if (parsedDecidesContext && !topScope.TokenReader.TryOptional(','))
						{
							topScope.TokenReader.Require(')');
						}
						else
						{
							ParseParameterList(function, new(topScope), function.GetPropertyParseOptions() | UhtPropertyParseOptions.NameIncluded);
						}

						// If we are parsing a verse callable coroutine, then treat the first argument as the return value
						if (firstArgIsReturnValue && function.Children.Count > 0)
						{
							UhtProperty firstProperty = (UhtProperty)function.Children[0];
							function.RemoveChildAt(0);
							if (!firstProperty.PropertyExportFlags.HasAnyFlags(UhtPropertyExportFlags.TVerseCall))
							{
								firstProperty.LogError("The first argument for a verse_callable coroutine must be TVerseCall<ReturnType>");
							}
							else if (firstProperty is not UhtVoidProperty)
							{
								firstProperty.PropertyFlags |= EPropertyFlags.Parm | EPropertyFlags.OutParm | EPropertyFlags.ReturnParm;
								returnValueProperty = firstProperty;
							}
						}

						// Add back in the return value
						if (returnValueProperty != null)
						{
							topScope.ScopeType.AddChild(returnValueProperty);
						}

						// determine whether this function should be 'const'
						if (topScope.TokenReader.TryOptional("const"))
						{
							if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.Native))
							{
								// @TODO: UCREMOVAL Reconsider?
								//Throwf(TEXT("'const' may only be used for native functions"));
							}

							function.FunctionFlags |= EFunctionFlags.Const;
							function.FunctionExportFlags |= UhtFunctionExportFlags.DeclaredConst;
						}

						// Try parsing metadata for the function
						specifierParser.ParseFieldMetaData();

						// COMPATIBILITY-TODO - Try to pull any comment following the declaration
						topScope.TokenReader.PeekToken();
						topScope.TokenReader.CommitPendingComments();

						topScope.AddFormattedCommentsAsTooltipMetaData();

						// 'final' and 'override' can appear in any order before an optional '= 0' pure virtual specifier
						bool foundFinal = topScope.TokenReader.TryOptional("final");
						bool foundOverride = topScope.TokenReader.TryOptional("override");
						if (!foundFinal && foundOverride)
						{
							foundFinal = topScope.TokenReader.TryOptional("final");
						}

						// Handle C++ style functions being declared as abstract
						if (topScope.TokenReader.TryOptional('='))
						{
							bool gotZero = topScope.TokenReader.TryOptionalConstInt(out int zeroValue);
							gotZero = gotZero && (zeroValue == 0);
							if (!gotZero || zeroValue != 0)
							{
								throw new UhtException(topScope.TokenReader, "Expected 0 to indicate function is abstract");
							}
						}

						// Look for the final keyword to indicate this function is sealed
						if (foundFinal)
						{
							// This is a final (prebinding, non-overridable) function
							function.FunctionFlags |= EFunctionFlags.Final;
							function.FunctionExportFlags |= UhtFunctionExportFlags.Final;
						}

						// Optionally consume a semicolon
						// This is optional to allow inline function definitions
						if (topScope.TokenReader.TryOptional(';'))
						{
							// Do nothing (consume it)
						}
						else if (topScope.TokenReader.TryPeekOptional('{'))
						{
							// Skip inline function bodies
							topScope.SkipDeclaration(new());
						}
					}
				}
				return UhtParseResult.Handled;
			}
		}

		/// <summary>
		/// Parse a function signature used as the type 'retval(arglist)'
		/// </summary>
		/// <param name="accessSpecifier">Access specifier for each argument</param>
		/// <param name="properties">Destination collection of properties</param>
		/// <param name="outer">Outer to assign the properties to</param>
		/// <param name="options">Property parsing options</param>
		/// <param name="tokenReader">Token reader</param>
		/// <param name="allowDecidesContext">If true, the argument list can begin with FDecidesContext, which marks the
		/// signature of a failable Verse function (i.e. TVerseFunction&lt;R(FDecidesContext, ...)&gt;).  No property is
		/// created for it.</param>
		/// <returns>True if the argument list began with FDecidesContext</returns>
		public static bool ParseFunctionSignature(UhtType outer, List<UhtProperty> properties, UhtAccessSpecifier accessSpecifier, UhtPropertyParseOptions options, IUhtTokenReader tokenReader,
			bool allowDecidesContext = false)
		{
			UhtPropertyParseArgs args = new(outer, tokenReader, accessSpecifier);

			// Parse the return type
			UhtProperty? returnValueProperty = null;
			UhtPropertyParser.ParseTopLevel(args, EPropertyFlags.None,
				options, UhtPropertyCategory.Return,
				(UhtPropertyParseArgs args, UhtProperty property, ref UhtToken nameToken) =>
				{
					property.PropertyFlags |= EPropertyFlags.Parm | EPropertyFlags.OutParm | EPropertyFlags.ReturnParm;
					returnValueProperty = property;
				});

			// Now parse the macro body
			tokenReader.Require('(');

			bool hasDecidesContext = allowDecidesContext && tokenReader.TryOptional("FDecidesContext");
			if (hasDecidesContext && !tokenReader.TryOptional(','))
			{
				tokenReader.Require(')');
			}
			else
			{
				ParseParameterList(args, options, false, properties);
			}

			// Add back in the return value
			if (returnValueProperty != null && returnValueProperty is not UhtVoidProperty)
			{
				properties.Add(returnValueProperty);
			}
			return hasDecidesContext;
		}

		private static void FinalizeFunctionSpecifiers(UhtFunction function)
		{
			if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.Net))
			{
				// Network replicated functions are always events
				function.FunctionFlags |= EFunctionFlags.Event;
			}
		}

		internal static bool IsValidateDelegateDeclaration(UhtToken token)
		{
			return (token.IsIdentifier() && token.Value.Span.StartsWith("DECLARE_DYNAMIC_", StringComparison.Ordinal));
		}

		/// <summary>
		/// Creates an ICollection that can be used to access the children elements of a type.
		/// The difference is that this method exposes Add via the type's AddChild method.
		/// </summary>
		/// <param name="container">The container being wrapped</param>
		struct TypeAdapter(UhtType container) : ICollection<UhtProperty>
		{
			public readonly int Count => container.Children.Count;
			public readonly bool IsReadOnly => false;
			public readonly void Add(UhtProperty item) => container.AddChild(item);
			public readonly void Clear() => throw new NotImplementedException();
			public readonly bool Contains(UhtProperty item) => throw new NotImplementedException();
			public readonly void CopyTo(UhtProperty[] array, int arrayIndex) => throw new NotImplementedException();
			public readonly IEnumerator<UhtProperty> GetEnumerator()
			{
				foreach (UhtType type in container.Children)
				{
					if (type is UhtProperty property)
					{
						yield return property;
					}
				}
			}
			public readonly bool Remove(UhtProperty item) => throw new NotImplementedException();
			readonly IEnumerator IEnumerable.GetEnumerator() => GetEnumerator();
		}

		private static void ParseParameterList(UhtFunction function, UhtPropertyParseArgs args, UhtPropertyParseOptions options)
			=> ParseParameterList(args, options, function.FunctionFlags.HasAnyFlags(EFunctionFlags.Net), new TypeAdapter(function));

		private static void ParseParameterList<CollectionType>(UhtPropertyParseArgs args, UhtPropertyParseOptions options, bool isNetFunc, CollectionType collection) where CollectionType : ICollection<UhtProperty>
		{
			UhtPropertyCategory propertyCategory = isNetFunc ? UhtPropertyCategory.ReplicatedParameter : UhtPropertyCategory.RegularParameter;
			EPropertyFlags disallowFlags = ~(EPropertyFlags.ParmFlags | EPropertyFlags.AutoWeak | EPropertyFlags.RepSkip | EPropertyFlags.UObjectWrapper | EPropertyFlags.NativeAccessSpecifiers);

			UhtAdvancedDisplayParameterHandler advancedDisplay = new(args.Outer.MetaData);

			args.TokenReader.RequireList(')', ',', false, () =>
			{
				UhtPropertyParser.ParseTopLevel(args, disallowFlags, options, propertyCategory,
					(UhtPropertyParseArgs args, UhtProperty property, ref UhtToken nameToken) =>
					{
						if (String.IsNullOrEmpty(property.SourceName))
						{
							property.SourceName = $"__{collection.Count}";
						}
						property.PropertyFlags |= EPropertyFlags.Parm;
						if (advancedDisplay.CanMarkMore() && advancedDisplay.ShouldMarkParameter(property.EngineName))
						{
							property.PropertyFlags |= EPropertyFlags.AdvancedDisplay;
						}

						// Parse an optional default value
						if (args.TokenReader.TryOptional('='))
						{
							property.DefaultValueTokens = args.TokenReader.TryOptionalDefaultValue([',', ')'], null);
						}

						// Let the caller know about the property
						collection.Add(property);
					});
			});
		}

		private static void AddFunction(UhtFunction function)
		{
			if (function.Session.IsScopeCompiled(function.DefineScope))
			{
				function.Outer?.AddChild(function);
			}
		}

		private static void SetFunctionNames(UhtFunction function)
		{
			// The source name won't have the suffix applied to delegate names, however, the engine name will
			// We use the engine name because we need to detect the suffix for delegates
			string functionName = function.EngineName;
			if (functionName.EndsWith(UhtFunction.GeneratedDelegateSignatureSuffix, StringComparison.Ordinal))
			{
				functionName = functionName[..^UhtFunction.GeneratedDelegateSignatureSuffix.Length];
			}

			function.UnMarshalAndCallName = "exec" + functionName;

			if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.BlueprintEvent))
			{
				function.MarshalAndCallName = functionName;
				if (function.FunctionFlags.HasAllFlags(EFunctionFlags.BlueprintEvent | EFunctionFlags.Native))
				{
					function.CppImplName = function.EngineName + "_Implementation";
				}
			}
			else if (function.FunctionFlags.HasAllFlags(EFunctionFlags.Native | EFunctionFlags.Net))
			{
				function.MarshalAndCallName = functionName;
				if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.NetResponse))
				{
					// Response function implemented by programmer and called directly from thunk
					function.CppImplName = function.EngineName;
				}
				else
				{
					if (function.CppImplName.Length == 0)
					{
						function.CppImplName = function.EngineName + "_Implementation";
					}
					else if (function.CppImplName == functionName)
					{
						function.LogError("Native implementation function must be different than original function name.");
					}

					if (function.CppValidationImplName.Length == 0 && function.FunctionFlags.HasAnyFlags(EFunctionFlags.NetValidate))
					{
						function.CppValidationImplName = function.EngineName + "_Validate";
					}
					else if (function.CppValidationImplName == functionName)
					{
						function.LogError("Validation function must be different than original function name.");
					}
				}
			}
			else if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.Delegate))
			{
				function.MarshalAndCallName = "delegate" + functionName;
			}

			if (function.CppImplName.Length == 0)
			{
				function.CppImplName = functionName;
			}

			if (function.MarshalAndCallName.Length == 0)
			{
				function.MarshalAndCallName = "event" + functionName;
			}
		}
	}
}
