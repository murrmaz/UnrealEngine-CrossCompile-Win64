// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Linq;
using System.Numerics;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Parsers;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;

namespace EpicGames.UHT.Exporters.CodeGen
{

	/// <summary>
	/// Helper class for collection where types exist in different define scope blocks
	/// </summary>
	/// <typeparam name="T"></typeparam>
	public struct UhtUsedDefineScopes<T> where T : UhtType
	{
		private bool _gotOne;
		private UhtDefineScope _soleScope;
		private UhtDefineScope _allScopes;
		private uint _present;
		private List<T>? _instances;

		/// <summary>
		/// Collection of instances
		/// </summary>
		public IReadOnlyList<T> Instances
		{
			get
			{
				_instances ??= [];
				return _instances;
			}
		}

		/// <summary>
		/// If true, there are no instances
		/// </summary>
		public readonly bool IsEmpty => _instances == null || _instances.Count == 0;

		/// <summary>
		/// If true, at least one instance had no scope
		/// </summary>
		public readonly bool HasNoneScope => HasScope(UhtDefineScope.None);

		/// <summary>
		/// If all types share the same scope, then the sole scope is that scope.  The value will be Invalid if the
		/// instances have different scopes.
		/// </summary>
		public readonly UhtDefineScope SoleScope => _soleScope;

		/// <summary>
		/// Collection of all scopes found in the types.  If 
		/// </summary>
		public readonly UhtDefineScope AllScopes => _allScopes;

		/// <summary>
		/// If any instance has no scope, then None is returned.  Otherwise AllScopes is returned.
		/// </summary>
		public readonly UhtDefineScope NoneAwareScopes => HasNoneScope ? UhtDefineScope.None : AllScopes;

		/// <summary>
		/// Constructor with initial range of types
		/// </summary>
		/// <param name="instances">Instances to initially add</param>
		public UhtUsedDefineScopes(IEnumerable<T> instances)
		{
			AddRange(instances);
		}

		/// <summary>
		/// Add an instance to the collection
		/// </summary>
		/// <param name="instance">Instance to be added</param>
		public void Add(T instance)
		{
			UhtDefineScope defineScope = instance.DefineScope;
			if (!_gotOne)
			{
				_soleScope = defineScope;
				_gotOne = true;
			}
			else if (_soleScope != UhtDefineScope.Invalid && _soleScope != defineScope)
			{
				_soleScope = UhtDefineScope.Invalid;
			}
			_allScopes |= defineScope;
			_present |= ScopeToMask(defineScope);
			_instances ??= [];
			_instances.Add(instance);
		}

		/// <summary>
		/// Add a range of instances to the collection
		/// </summary>
		/// <param name="instances">Collection of instances</param>
		public void AddRange(IEnumerable<T> instances)
		{
			foreach (T instance in instances)
			{
				Add(instance);
			}
		}

		/// <summary>
		/// Check to see if the given scope has instances
		/// </summary>
		/// <param name="defineScope">Scope to test</param>
		/// <returns>True if the scope has elements</returns>
		public readonly bool HasScope(UhtDefineScope defineScope)
		{
			return (_present & ScopeToMask(defineScope)) != 0;
		}

		/// <summary>
		/// Update the list to by ordered by the define scope
		/// </summary>
		public readonly void OrderByDefineScope()
		{
			_instances?.SortBy(x => x.DefineScope);
		}

		/// <summary>
		/// Enumerate all of the used defined scopes
		/// </summary>
		/// <returns>Enumeration</returns>
		public readonly IEnumerable<UhtDefineScope> EnumerateDefinedScopes()
		{
			for (uint mask = 1; mask <= _present; mask <<= 1)
			{
				if ((mask & _present) != 0)
				{
					yield return (UhtDefineScope)(mask >> 1);
				}
			}
		}

		/// <summary>
		/// Enumerate all of the used defined scopes
		/// </summary>
		/// <returns>Enumeration</returns>
		public readonly IEnumerable<UhtDefineScope> EnumerateDefinedScopesNoneAtEnd()
		{
			for (uint mask = 1 << 1; mask <= _present; mask <<= 1)
			{
				if ((mask & _present) != 0)
				{
					yield return (UhtDefineScope)(mask >> 1);
				}
			}

			// At this time, we always return None
			yield return UhtDefineScope.None;
		}

		private static uint ScopeToMask(UhtDefineScope defineScope)
		{
			return defineScope == UhtDefineScope.None ? 1 : (uint)defineScope << 1;
		}
	}

	/// <summary>
	/// Represents a possible next element in a collection of instances
	/// </summary>
	/// <typeparam name="T">Type of instance</typeparam>
	/// <param name="DefineScope">The define scope of the instance</param>
	/// <param name="Instance">Next instance of null if this is an added null at the end of the table</param>
	/// <param name="InstanceIndex">Index of the next instance or -1 for a added ending null</param>
	public record struct UhtDefineScopeNext<T>(UhtDefineScope DefineScope, T? Instance, int InstanceIndex) where T : UhtType;

	/// <summary>
	/// This class takes a collection of instances with define scopes.  It provides the ability to 
	/// create a transition graph that provides the possible instances that can be reached 
	/// when transitioning to index 'n'.
	/// 
	/// The algorithm breaks up the collection of instances into a series of segments where every
	/// segment is a consecutive list of instances sharing the same scope.
	/// 
	/// When generation the possbile transitions to a given instance index, the following will happen:
	/// 
	/// 1) If the index isn't at the start of a segment, then we just return that index as a single 
	///    element.
	///    
	/// 2) If the index is at the start of a segment with no define scope, then just return that instance.
	/// 
	/// 3) If the index is at the start of a segment with define scopes, then return that segment
	///    and all following segments until a segment that is always enabled with the outer is reached
	///    (no define scope, or only the outer's defines).  That segment is included in the set.  The
	///    collection keeps declaration order, since the first enabled segment is the destination, and
	///    segments that an earlier one always shadows are left out.
	/// </summary>
	internal class UhtDefineScopeNexts<T> where T : UhtType
	{
		record struct Segment(UhtDefineScope DefineScope, int StartIndex);

		private const int InitialSize = 32;
		private static readonly List<T> s_emptyList = [];
		private IReadOnlyList<T>? _instances;
		private int[] _segmentLookup = new int[InitialSize];
		private Segment[] _segments = new Segment[InitialSize];
		private UhtDefineScopeNext<T>[] _destinations = new UhtDefineScopeNext<T>[InitialSize + 1];
		private int _segmentCount = 0;
		private UhtDefineScope _outerScope = UhtDefineScope.None;

		public IReadOnlyList<T> Instances
		{
			get => _instances ?? s_emptyList;
			set
			{
				_instances = value;
				PopulateSegments();
			}
		}

		public UhtDefineScopeNexts()
		{
		}

		private void PopulateSegments()
		{
			if (_instances == null || _instances.Count == 0)
			{
				_segmentCount = 0;
				return;
			}

			// We need this outer scope when generating the series of next elements
			_outerScope = _instances[0].Outer!.DefineScope;
			if (_outerScope == UhtDefineScope.Invalid)
			{
				_outerScope = UhtDefineScope.None;
			}

			// If need be, resize the scratch buffers
			if (_instances.Count > _segmentLookup.Length)
			{
				int size = (int)BitOperations.RoundUpToPowerOf2((uint)_instances.Count);
				_segmentLookup = new int[size];
				_segments = new Segment[size];
				_destinations = new UhtDefineScopeNext<T>[size + 1];
			}

			// Complete the instances
			_segmentCount = 0;
			for (int index = 0; index < _instances.Count; index++)
			{
				T instance = _instances[index];

				// Don't include delegates in the collection
				if (instance is UhtFunction function && function.FunctionFlags.HasAnyFlags(EFunctionFlags.Delegate))
				{
					_segmentLookup[index] = -1;
				}
				else
				{
					if (_segmentCount == 0 || _segments[_segmentCount - 1].DefineScope != instance.DefineScope)
					{
						_segments[_segmentCount] = new(instance.DefineScope, index);
						_segmentCount++;
					}
					_segmentLookup[index] = _segmentCount - 1;
				}
			}
		}

		/// <summary>
		/// For a given index, return all the valid transitions from the given index.
		/// 
		/// NOTES:
		/// 
		/// 1) The resulting collection is invalidated if GetDestinations is called again.
		/// 2) The collection is in declaration order: the first element whose define scope is enabled is the destination.
		/// </summary>
		/// <param name="fromIndex">The index from which we are transitioning.  Use -1 for transitions to the first instance(s)</param>
		/// <returns>Span of the possible destinations, in priority order.</returns>
		public ReadOnlyMemory<UhtDefineScopeNext<T>> GetNexts(int fromIndex)
		{

			// Validate the fromIndex
			if (fromIndex == -1)
			{
				// fall through
			}
			else
			{
				ArgumentOutOfRangeException.ThrowIfNegative(fromIndex, nameof(fromIndex));
				ArgumentOutOfRangeException.ThrowIfGreaterThanOrEqual(fromIndex, _instances!.Count, nameof(fromIndex));

				// If the from index points to something that was culled, then return nothing
				if (_segmentLookup[fromIndex] == -1)
				{
					return ReadOnlyMemory<UhtDefineScopeNext<T>>.Empty;
				}
			}

			// Look for the first index that hasn't been culled.
			int index = fromIndex + 1;
			while (index < _instances!.Count && _segmentLookup[index] == -1)
			{
				index++;
			}
			if (index == _instances!.Count)
			{
				return ReadOnlyMemory<UhtDefineScopeNext<T>>.Empty;
			}

			// Get the segment containing the index
			int currentSegment = _segmentLookup[index];

			// If the segment doesn't start with the given index, then we are 
			// transitioning from an index in the same segment.  Just return
			// the index.
			{
				Segment segment = _segments[currentSegment];
				if (segment.StartIndex != index)
				{
					_destinations[0] = new(segment.DefineScope, _instances[index], index);
					return _destinations.AsMemory()[..1];
				}
			}

			// Populate the output with the current segment and the following ones, in declaration order,
			// until we reach one that is compiled whenever the outer is.  The destination is the first
			// segment whose scope is enabled, so the generated #if/#elif blocks must keep this order: a
			// segment declared later must never win over an enabled earlier one, even if its scope has
			// more defines (i.e. WITH_TESTS followed by WITH_EDITORONLY_DATA && WITH_TESTS).
			int outCount = 0;
			foreach (Segment segment in _segments[currentSegment.._segmentCount])
			{
				if (!IsShadowed(segment.DefineScope, outCount))
				{
					_destinations[outCount++] = new(segment.DefineScope, _instances[segment.StartIndex], segment.StartIndex);
				}
				if (IsAlwaysEnabled(segment.DefineScope))
				{
					break;
				}
			}

			// If the last element can be compiled out, then we need to add a null scope.
			if (!IsAlwaysEnabled(_destinations[outCount - 1].DefineScope))
			{
				_destinations[outCount++] = new(UhtDefineScope.None, null, -1);
			}
			return _destinations.AsMemory()[..outCount];
		}

		/// <summary>
		/// True if the scope is enabled whenever the outer is: either it has no define or all its defines are the outer's.
		/// </summary>
		private bool IsAlwaysEnabled(UhtDefineScope defineScope)
		{
			return defineScope == UhtDefineScope.None || (defineScope & ~_outerScope) == UhtDefineScope.None;
		}

		/// <summary>
		/// True if one of the first destinationCount destinations is always enabled when the given scope is,
		/// i.e. its defines are a subset of the scope's.  Such a scope can never be the destination.
		/// </summary>
		private bool IsShadowed(UhtDefineScope defineScope, int destinationCount)
		{
			foreach (UhtDefineScopeNext<T> destination in _destinations.AsSpan()[..destinationCount])
			{
				if ((destination.DefineScope & defineScope) == destination.DefineScope)
				{
					return true;
				}
			}
			return false;
		}
	}

	/// <summary>
	/// Helper struct to use a cache of UhtDefineScopeNexts instances.
	/// </summary>
	/// <typeparam name="T"></typeparam>
	internal readonly struct UhtDefineScopeAutoNexts<T> : IDisposable where T : UhtType
	{
		private static readonly ConcurrentBag<UhtDefineScopeNexts<T>> s_bag = [];
		public UhtDefineScopeNexts<T>? Nexts { get; }

		public ReadOnlyMemory<UhtDefineScopeNext<T>> GetNexts(int fromIndex)
		{
			return Nexts != null ? Nexts.GetNexts(fromIndex) : ReadOnlyMemory<UhtDefineScopeNext<T>>.Empty;
		}

		public UhtDefineScopeAutoNexts(UhtSession session, IReadOnlyList<T> instances)
		{
			if (session.IsUsingCompiledInObjectFormat(UhtCompiledInObjectFormat.ConstInit))
			{
				Nexts = s_bag.TryTake(out UhtDefineScopeNexts<T>? instance) ? instance : new();
				Nexts.Instances = instances;
			}
			else
			{
				Nexts = null;
			}
		}

		/// <inheritdoc/>
		public void Dispose()
		{
			if (Nexts != null)
			{
				s_bag.Add(Nexts);
			}
		}
	}

	/// <summary>
	/// Formats the expression for a define scope
	/// </summary>
	public record struct UhtDefineScopeExpression(UhtDefineScope DefineScope) : ISpanFormattable
	{
		/// <inheritdoc/>
		public override readonly string ToString() => $"{this}";

		/// <summary>
		/// Convert to a string
		/// </summary>
		/// <param name="format"></param>
		/// <param name="formatProvider"></param>
		/// <returns></returns>
		public readonly string ToString(string? format, IFormatProvider? formatProvider) => $"{this}";

		/// <summary>
		/// Format the expression
		/// </summary>
		/// <param name="destination"></param>
		/// <param name="charsWritten"></param>
		/// <param name="format"></param>
		/// <param name="provider"></param>
		/// <returns></returns>
		public bool TryFormat(Span<char> destination, out int charsWritten, ReadOnlySpan<char> format, IFormatProvider? provider)
		{
			charsWritten = 0;
			if (DefineScope == UhtDefineScope.None || DefineScope == UhtDefineScope.Invalid)
			{
				return true;
			}

			int scopes = (int)DefineScope;
			UhtFirstCheck firstCheck = new();
			for (int mask = 1; mask <= scopes; mask <<= 1)
			{
				if ((mask & scopes) != 0)
				{
					UhtCompilerDirective directive = ((UhtDefineScope)(mask & scopes)).GetCompilerDirective();
					if (!destination.TryWrite($"{(firstCheck.CheckNotFirst() ? " && " : null)}{directive.GetCompilerDirectiveText()}", out int innerCharsWritten))
					{
						return false;
					}
					charsWritten += innerCharsWritten;
					destination = destination[innerCharsWritten..];
				}
			}
			return true;
		}
	}

	/// <summary>
	/// Defines the different types of preprocessor statements that can be generated for define scope
	/// </summary>
	public enum UhtDefineScopePreprocessorType
	{
		/// <summary>
		/// #if block
		/// </summary>
		If,

		/// <summary>
		/// #else block
		/// </summary>
		Else,

		/// <summary>
		/// #elif block
		/// </summary>
		ElseIf,

		/// <summary>
		/// #endif block
		/// </summary>
		EndIf,
	}

	/// <summary>
	/// Formats the expression for a define scope
	/// </summary>
	public record struct UhtDefineScopePreprocessor(UhtDefineScope DefineScope, UhtDefineScopePreprocessorType Type) : ISpanFormattable
	{
		/// <inheritdoc/>
		public override readonly string ToString() => $"{this}";

		/// <summary>
		/// Convert to a string
		/// </summary>
		/// <param name="format"></param>
		/// <param name="formatProvider"></param>
		/// <returns></returns>
		public readonly string ToString(string? format, IFormatProvider? formatProvider) => $"{this}";

		/// <summary>
		/// Format the expression
		/// </summary>
		/// <param name="destination"></param>
		/// <param name="charsWritten"></param>
		/// <param name="format"></param>
		/// <param name="provider"></param>
		/// <returns></returns>
		public bool TryFormat(Span<char> destination, out int charsWritten, ReadOnlySpan<char> format, IFormatProvider? provider)
		{
			charsWritten = 0;
			if (DefineScope == UhtDefineScope.None || DefineScope == UhtDefineScope.Invalid)
			{
				return true;
			}

			string macro = Type switch 
			{
				UhtDefineScopePreprocessorType.If => "#if ",
				UhtDefineScopePreprocessorType.Else => "#else // ",
				UhtDefineScopePreprocessorType.ElseIf => "#elif ",
				UhtDefineScopePreprocessorType.EndIf => "#endif // ",
				_ => throw new NotImplementedException("Unknown preprocessor type specified"),
			};

			return destination.TryWrite($"{macro}{DefineScope.Expression}\r\n", out charsWritten);
		}
	}

	/// <summary>
	/// Helper extensions when working with defined scope collections.
	/// 
	/// This class helps with producing consistent and correct code that works with the DefineScope element in UhtType.
	/// 
	/// In generated header files, it supports two flavors of macro definitions used to generate the body macro.
	/// 
	/// The multi macro style will generate one macro for each unique combination of DefineScope found.  Only the instances
	/// that match the DefineScope will be placed in that macro.  The macros will be generated in such a way that they 
	/// will always be present and each much be included in the generated body macro.  This style is used to generate
	/// declarations as needed.
	/// 
	/// The single macro style will generate a single macro, but that macro will appear multiple times depending on
	/// each combination of the DefineScope combinations required.  Each macro will have a complete set of instances
	/// filtered by the DefineScope.  This style is used to populate such things as enum definitions needed by the engine.
	/// 
	/// In generated cpp files, there is support for enumerating through all the instances and emitting the appropriate
	/// #if block to include instances based on their DefineScope.
	/// </summary>
	internal static class UhtUsedDefineScopesExtensions
	{

#pragma warning disable CA1034 // Nested types should not be visible
		extension(UhtDefineScope defineScope)
#pragma warning restore CA1034 // Nested types should not be visible
		{

			/// <summary>
			/// Return the expression formattable for a define scope
			/// </summary>
			/// <returns></returns>
			public UhtDefineScopeExpression Expression => new(defineScope);

			/// <summary>
			/// Return preprocessor line
			/// </summary>
			public UhtDefineScopePreprocessor IfPreprocessor => new(defineScope, UhtDefineScopePreprocessorType.If);

			/// <summary>
			/// Return preprocessor line
			/// </summary>
			public UhtDefineScopePreprocessor ElsePreprocessor => new(defineScope, UhtDefineScopePreprocessorType.Else);

			/// <summary>
			/// Return preprocessor line
			/// </summary>
			public UhtDefineScopePreprocessor ElseIfPreprocessor => new(defineScope, UhtDefineScopePreprocessorType.ElseIf);

			/// <summary>
			/// Return preprocessor line
			/// </summary>
			public UhtDefineScopePreprocessor EndIfPreprocessor => new(defineScope, UhtDefineScopePreprocessorType.EndIf);
		}

		/// <summary>
		/// Append a macro scoped macro
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="defineScope">Specified scope</param>
		/// <param name="appendAction">Action to invoke to append an instance</param>
		/// <returns>String builder</returns>
		public static StringBuilder AppendScoped(this StringBuilder builder, UhtDefineScope defineScope, Action<StringBuilder> appendAction)
		{
			using UhtPreprocessorConditionalBlock blockEmitter = new(builder, defineScope);
			appendAction(builder);
			return builder;
		}

		/// <summary>
		/// Append multiple  for the given collection of scopes
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Defined scope instances</param>
		/// <param name="appendAction">Action to invoke to append an instance</param>
		/// <returns>String builder</returns>
		public static StringBuilder AppendMultiScoped<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, Action<StringBuilder, IEnumerable<T>> appendAction) where T : UhtType
		{
			foreach (UhtDefineScope defineScope in instances.EnumerateDefinedScopes())
			{
				AppendScoped(builder, defineScope, builder => appendAction(builder, instances.Instances!.Where(x => x.DefineScope == defineScope)));
			}
			return builder;
		}

		/// <summary>
		/// Append a macro scoped macro
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="defineScope">Specified scope</param>
		/// <param name="defineFactory">Factory used to generated GENERATE_BODY defines</param>
		/// <param name="outerType">Output type owning the instances</param>
		/// <param name="suffix">Macro being created</param>
		/// <param name="includeSuffix">If true, include such things as _EOD onto the macro name</param>
		/// <param name="appendAction">Action to invoke to append an instance</param>
		/// <returns>String builder</returns>
		public static StringBuilder AppendScopedMacro(this StringBuilder builder, UhtDefineScope defineScope,
			UhtPreprocessorDefineFactory defineFactory, UhtType outerType, UhtSuffix suffix, bool includeSuffix, Action<StringBuilder> appendAction)
		{
			using (UhtPreprocessorConditionalBlock blockEmitter = new(builder, defineScope))
			{
				using (UhtPreprocessorDefine macro = defineFactory.Make(builder, outerType, suffix, defineScope, includeSuffix))
				{
					appendAction(builder);
				}

				// We can skip writing the macros if there are no properties to declare, as the 'if' and 'else' would be the same
				if (defineScope != UhtDefineScope.None)
				{
					// Trim the extra newlines added after the macro generator
					if (builder.Length > 4 &&
						builder[^4] == '\r' &&
						builder[^3] == '\n' &&
						builder[^2] == '\r' &&
						builder[^1] == '\n')
					{
						builder.Length -= 4;
					}

					builder.Append($"{defineScope.ElsePreprocessor}");
					using UhtPreprocessorDefine macro = defineFactory.Make(builder, outerType, suffix, defineScope, includeSuffix); // Empty macro
				}
			}

			if (defineScope != UhtDefineScope.None)
			{
				builder.Append("\r\n\r\n");
			}
			return builder;
		}

		/// <summary>
		/// Append multi macros for the given collection of scopes
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Defined scope instances</param>
		/// <param name="defineFactory">Factory used to generated GENERATE_BODY defines</param>
		/// <param name="outerType">Output type owning the instances</param>
		/// <param name="suffix">Macro being created</param>
		/// <param name="appendAction">Action to invoke to append an instance</param>
		/// <returns>String builder</returns>
		public static StringBuilder AppendMultiScopedMacros<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances,
			UhtPreprocessorDefineFactory defineFactory, UhtType outerType, UhtSuffix suffix, Action<StringBuilder, IEnumerable<T>> appendAction) where T : UhtType
		{
			foreach (UhtDefineScope defineScope in instances.EnumerateDefinedScopes())
			{
				AppendScopedMacro(builder, defineScope, defineFactory, outerType, suffix, true,
					builder => appendAction(builder, instances.Instances.Where(x => x.DefineScope == defineScope)));
			}
			return builder;
		}

		/// <summary>
		/// Append a single macro, where the macro -same- definition can exist inside of define scopes where
		/// the instances contained are all instances that would be satisfied by a scope.
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Defined scope instances</param>
		/// <param name="defineFactory">Factory used to generated GENERATE_BODY defines</param>
		/// <param name="outerType">Output type owning the instances</param>
		/// <param name="suffix">Macro being created</param>
		/// <param name="appendAction">Action to invoke to append an instance</param>
		/// <returns>String builder</returns>
		public static StringBuilder AppendSingleMacro<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, UhtPreprocessorDefineFactory defineFactory, 
			UhtType outerType, UhtSuffix suffix, Action<StringBuilder, IEnumerable<T>> appendAction) where T : UhtType
		{
			if (instances.SoleScope == UhtDefineScope.None)
			{
				using UhtPreprocessorDefine macro = defineFactory.Make(builder, outerType, suffix);
				appendAction(builder, instances.Instances);
			}
			else
			{
				UhtFirstCheck firstCheck = new();
				foreach (UhtDefineScope defineScope in instances.EnumerateDefinedScopesNoneAtEnd())
				{
					if (firstCheck.CheckFirst())
					{
						builder.Append($"{defineScope.IfPreprocessor}");
					}
					else if (defineScope != UhtDefineScope.None)
					{
						builder.Append($"{defineScope.ElseIfPreprocessor}");
					}
					else
					{
						builder.Append("#else\r\n");
					}
					using (UhtPreprocessorDefine macro = defineFactory.Make(builder, outerType, suffix))
					{
						appendAction(builder, instances.Instances.Where(x => (x.DefineScope & ~defineScope) == 0));
					}
					if (builder.Length > 4 &&
						builder[^4] == '\r' &&
						builder[^3] == '\n' &&
						builder[^2] == '\r' &&
						builder[^1] == '\n')
					{
						builder.Length -= 4;
					}
				}
				builder.Append("#endif\r\n\r\n\r\n");
			}
			return builder;
		}

		/// <summary>
		/// Append each instance to the builder
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Defined scope instances</param>
		/// <param name="appendAction">Action to invoke</param>
		/// <returns>String builder</returns>
		public static StringBuilder AppendInstances<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, Action<StringBuilder, T, int> appendAction) where T : UhtType
		{
			return builder.AppendInstances(instances, null, appendAction, null);
		}

		/// <summary>
		/// Append each instance to the builder
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Defined scope instances</param>
		/// <param name="preambleAction">Action to invoke prior to first instance</param>
		/// <param name="appendAction">Action to invoke</param>
		/// <param name="postambleAction">Action to invoke following all instances</param>
		/// <returns>String builder</returns>
		public static StringBuilder AppendInstances<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, 
			Action<StringBuilder>? preambleAction, Action<StringBuilder, T, int> appendAction, Action<StringBuilder>? postambleAction) where T : UhtType
		{
			if (!instances.IsEmpty)
			{
				using UhtPreprocessorConditionalBlock blockEmitter = new(builder, instances.SoleScope);
				preambleAction?.Invoke(builder);
				for (int index = 0; index < instances.Instances.Count; index++)
				{
					T instance = instances.Instances[index];
					blockEmitter.Set(instance.DefineScope);
					appendAction(builder, instance, index);
				}

				// Make sure the postamble run with the proper initial scope
				blockEmitter.Set(instances.SoleScope);
				postambleAction?.Invoke(builder);
			}
			return builder;
		}

		/// <summary>
		/// Append an #if line that is true when the define scope of at least one of the instances is active. Each instance's
		/// whole scope is one term, so an instance under WITH_EDITOR and WITH_TESTS gives (WITH_EDITOR &amp;&amp; WITH_TESTS),
		/// not either of them alone.
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Defined scope instances, none of them without a scope</param>
		/// <returns>Destination builder</returns>
		public static StringBuilder AppendIfAnyScope<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances) where T : UhtType
		{
			builder.Append("#if ");
			UhtFirstCheck firstCheck = new();
			foreach (UhtDefineScope defineScope in instances.Instances.Select(x => x.DefineScope).Distinct())
			{
				builder.Append($"{(firstCheck.CheckNotFirst() ? " || " : null)}({defineScope.Expression})");
			}
			return builder.Append("\r\n");
		}

		/// <summary>
		/// Append an array view construction expression for the given instances
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Collected instances</param>
		/// <param name="identifier">Name of the array</param>
		/// <param name="tabs">Number of tabs to start the line</param>
		/// <param name="endl">Text to end the line</param>
		/// <returns>Destination builder</returns>
		public static StringBuilder AppendArrayView<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, UhtCppIdentifier identifier, int tabs, string endl) where T : UhtType
		{
			UhtDefineScope noneAwareScopes = instances.NoneAwareScopes;

			// We have no instances in the collection, the list will always be empty
			if (instances.IsEmpty)
			{
				builder.Append($"{tabs.Tabs}{{}}{endl}");
			}

			// If we have any instances that have no scope, then we can always just reference the array
			else if (noneAwareScopes == UhtDefineScope.None)
			{
				builder.Append($"{tabs.Tabs}MakeConstArrayView({identifier}){endl}");
			}

			// If the only scope we have is WITH_EDITORONLY_DATA, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.EditorOnlyData)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITORONLY_DATA(MakeConstArrayView({identifier}), {{}}){endl}");
			}

			// If the only scope we have is WITH_EDITOR, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.Editor)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITOR(MakeConstArrayView({identifier}), {{}}){endl}");
			}

			// Otherwise we have many different scopes but no none scope, must generate #if block
			else
			{
				builder.Append("\r\n");
				builder.Append($"{instances.AllScopes.IfPreprocessor}");
				builder.Append($"{tabs.Tabs}MakeConstArrayView({identifier}){endl}");
				builder.Append($"{instances.AllScopes.ElsePreprocessor}");
				builder.Append($"{tabs.Tabs}{{}}{endl}");
				builder.Append($"{instances.AllScopes.EndIfPreprocessor}");
			}
			return builder;
		}

		/// <summary>
		/// Append the given array list and count as arguments to a structure constructor
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Collected instances</param>
		/// <param name="identifier">Name of the array</param>
		/// <param name="tabs">Number of tabs to start the line</param>
		/// <param name="endl">Text to end the line</param>
		/// <returns>Destination builder</returns>
		public static StringBuilder AppendArrayPtrAndCountLine<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, UhtCppIdentifier identifier, int tabs, string endl) where T : UhtType
		{
			UhtDefineScope noneAwareScopes = instances.NoneAwareScopes;

			// We have no instances in the collection, the list will always be empty
			if (instances.IsEmpty)
			{
				builder.Append($"{tabs.Tabs}nullptr, 0{endl}");
			}

			// If we have any instances that have no scope, then we can always just reference the array
			else if (noneAwareScopes == UhtDefineScope.None)
			{
				builder.Append($"{tabs.Tabs}{identifier}, UE_ARRAY_COUNT({identifier}){endl}");
			}

			// If the only scope we have is WITH_EDITORONLY_DATA, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.EditorOnlyData)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITORONLY_DATA({identifier}, nullptr), IF_WITH_EDITORONLY_DATA(UE_ARRAY_COUNT({identifier}), 0){endl}");
			}

			// If the only scope we have is WITH_EDITOR, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.Editor)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITOR({identifier}, nullptr), IF_WITH_EDITOR(UE_ARRAY_COUNT({identifier}), 0){endl}");
			}

			// Otherwise we have many different scopes but no none scope, must generate #if block
			else
			{
				builder.Append($"{instances.AllScopes.IfPreprocessor}");
				builder.Append($"{tabs.Tabs}{identifier}, UE_ARRAY_COUNT({identifier}){endl}");
				builder.Append($"{instances.AllScopes.ElsePreprocessor}");
				builder.Append($"{tabs.Tabs}nullptr, 0{endl}");
				builder.Append($"{instances.AllScopes.EndIfPreprocessor}");
			}
			return builder;
		}

		/// <summary>
		/// Append the given array list as arguments to a structure constructor
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Collected instances</param>
		/// <param name="identifier">Name of the array</param>
		/// <param name="tabs">Number of tabs to start the line</param>
		/// <param name="endl">Text to end the line</param>
		/// <returns>Destination builder</returns>
		public static StringBuilder AppendArrayPtrLine<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, UhtCppIdentifier identifier, int tabs, string endl) where T : UhtType
		{
			UhtDefineScope noneAwareScopes = instances.NoneAwareScopes;

			// We have no instances in the collection, the list will always be empty
			if (instances.IsEmpty)
			{
				builder.Append($"{tabs.Tabs}nullptr{endl}");
			}

			// If we have any instances that have no scope, then we can always just reference the array
			else if (noneAwareScopes == UhtDefineScope.None)
			{
				builder.Append($"{tabs.Tabs}{identifier}{endl}");
			}

			// If the only scope we have is WITH_EDITORONLY_DATA, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.EditorOnlyData)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITORONLY_DATA({identifier}, nullptr){endl}");
			}

			// If the only scope we have is WITH_EDITOR, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.Editor)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITOR({identifier}, nullptr){endl}");
			}

			// Otherwise we have many different scopes but no none scope, must generate #if block
			else
			{
				builder.Append($"{instances.AllScopes.IfPreprocessor}");
				builder.Append($"{tabs.Tabs}{identifier}{endl}");
				builder.Append($"{instances.AllScopes.ElsePreprocessor}");
				builder.Append($"{tabs.Tabs}nullptr{endl}");
				builder.Append($"{instances.AllScopes.EndIfPreprocessor}");
			}
			return builder;
		}

		/// <summary>
		/// Append the given array count as arguments to a structure constructor
		/// </summary>
		/// <param name="builder">Destination builder</param>
		/// <param name="instances">Collected instances</param>
		/// <param name="identifier">Name of the array</param>
		/// <param name="tabs">Number of tabs to start the line</param>
		/// <param name="endl">Text to end the line</param>
		/// <returns>Destination builder</returns>
		public static StringBuilder AppendArrayCountLine<T>(this StringBuilder builder, UhtUsedDefineScopes<T> instances, UhtCppIdentifier identifier, int tabs, string endl) where T : UhtType
		{
			UhtDefineScope noneAwareScopes = instances.NoneAwareScopes;

			// We have no instances in the collection, the list will always be empty
			if (instances.IsEmpty)
			{
				builder.Append($"{tabs.Tabs}0{endl}");
			}

			// If we have any instances that have no scope, then we can always just reference the array
			else if (noneAwareScopes == UhtDefineScope.None)
			{
				builder.Append($"{tabs.Tabs}UE_ARRAY_COUNT({identifier}){endl}");
			}

			// If the only scope we have is WITH_EDITORONLY_DATA, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.EditorOnlyData)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITORONLY_DATA(UE_ARRAY_COUNT({identifier}), 0){endl}");
			}

			// If the only scope we have is WITH_EDITOR, then we can use the existing macros
			else if (noneAwareScopes == UhtDefineScope.Editor)
			{
				builder.Append($"{tabs.Tabs}IF_WITH_EDITOR(UE_ARRAY_COUNT({identifier}), 0){endl}");
			}

			// Otherwise we have many different scopes but no none scope, must generate #if block
			else
			{
				builder.Append($"{instances.AllScopes.IfPreprocessor}");
				builder.Append($"{tabs.Tabs}UE_ARRAY_COUNT({identifier}){endl}");
				builder.Append($"{instances.AllScopes.ElsePreprocessor}");
				builder.Append($"{tabs.Tabs}0{endl}");
				builder.Append($"{instances.AllScopes.EndIfPreprocessor}");
			}
			return builder;
		}

		/// <summary>
		/// Append either the first or next property function. 
		/// </summary>
		/// <param name="builder"></param>
		/// <param name="propertyNexts"></param>
		/// <param name="fromIndex"></param>
		/// <param name="tabs"></param>
		/// <returns></returns>
		public static StringBuilder AppendNextFunction(this StringBuilder builder, UhtDefineScopeNexts<UhtProperty> propertyNexts, int fromIndex, int tabs)
		{
			ReadOnlySpan<UhtDefineScopeNext<UhtProperty>> nexts = propertyNexts.GetNexts(fromIndex).Span;

			// For nexts that isn't the first one, we just ignore the append request if we don't have more than one
			if (fromIndex >= 0 && nexts.Length <= 1)
			{
				return builder;
			}

			// Note that the caller is responsible for ensuring this is scoped to when this property is defined
			if (fromIndex >= 0)
			{
				builder.Append($"{tabs.Tabs}static consteval FProperty* GetNextProperty_{propertyNexts.Instances[fromIndex].EngineName}() {{\r\n");
			}
			else
			{
				builder.Append($"{tabs.Tabs}consteval FProperty* UHT_STATICS::GetFirstProperty() {{\r\n");
			}

			return builder
				.AppendScopeLink(nexts, tabs + 1, "return ", ";\r\n")
				.Append($"{tabs.Tabs}}}\r\n");
		}

		/// <summary>
		/// Append a link which resolves to a different object under different preprocessor definitions
		/// </summary>
		/// <param name="builder"></param>
		/// <param name="nexts"></param>
		/// <param name="tabs"></param>
		/// <param name="prefix"></param>
		/// <param name="endl"></param>
		/// <returns></returns>
		public static StringBuilder AppendScopeLink(this StringBuilder builder, ReadOnlySpan<UhtDefineScopeNext<UhtProperty>> nexts, int tabs, string? prefix, string? endl)
		{
			if (nexts.Length == 0)
			{
				return builder.Append($"{tabs.Tabs}{prefix}nullptr{endl}");
			}

			using (UhtPreprocessorConditionalBlock blockEmitter = new(builder, nexts[0].DefineScope))
			{
				foreach (UhtDefineScopeNext<UhtProperty> next in nexts)
				{
					blockEmitter.Set(next.DefineScope);
					builder.Append($"{tabs.Tabs}{prefix}");
					builder.AppendConstInitPtr(next.Instance, UhtNames.GetPropertyIdentifier(next.Instance), 0, endl);
				}
			}
			return builder;
		}

		/// <summary>
		/// Append the first function for functions
		/// </summary>
		/// <param name="builder"></param>
		/// <param name="linker"></param>
		/// <param name="nexts"></param>
		/// <param name="tabs"></param>
		/// <returns></returns>
		public static StringBuilder AppendFirstFunction(this StringBuilder builder, IUhtObjectLinker linker, ReadOnlySpan<UhtDefineScopeNext<UhtFunction>> nexts, int tabs)
		{
			builder.Append($"{tabs.Tabs}static consteval UFunction* GetFirstFunction()\r\n");
			builder.Append($"{tabs.Tabs}{{\r\n");
			builder.AppendScopeLink(linker, nexts, tabs + 1, "return ", ";\r\n");
			builder.Append($"{tabs.Tabs}}}\r\n");
			return builder;
		}

		/// <summary>
		/// Append a link which resolves to a different object under different preprocessor definitions
		/// </summary>
		/// <param name="builder"></param>
		/// <param name="linker"></param>
		/// <param name="nexts"></param>
		/// <param name="tabs"></param>
		/// <param name="prefix"></param>
		/// <param name="endl"></param>
		/// <returns></returns>
		public static StringBuilder AppendScopeLink(this StringBuilder builder, IUhtObjectLinker linker, ReadOnlySpan<UhtDefineScopeNext<UhtFunction>> nexts, int tabs, string? prefix, string? endl)
		{
			if (nexts.Length == 0)
			{
				return builder.Append($"{tabs.Tabs}{prefix}nullptr{endl}");
			}

			using (UhtPreprocessorConditionalBlock blockEmitter = new(builder, nexts[0].DefineScope))
			{
				foreach (UhtDefineScopeNext<UhtFunction> next in nexts)
				{
					blockEmitter.SetElse(next.DefineScope);
					builder.Append($"{tabs.Tabs}{prefix}{linker.ConstInitSingletonRef(next.Instance)}{endl}");
				}
			}
			return builder;
		}
	}
}
