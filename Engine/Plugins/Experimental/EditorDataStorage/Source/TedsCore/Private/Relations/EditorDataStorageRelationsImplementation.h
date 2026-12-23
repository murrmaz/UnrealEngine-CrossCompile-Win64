// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "DataStorage/Features.h"
#include "DataStorage/Handles.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Containers/Map.h"
#include "Mass/EntityRelations.h"
#include "Mass/RelationManager.h"
#include "Misc/EnumClassFlags.h"
#include "Misc/MemStack.h"
#include "Queries/StagedColumnRegistry.h"
#include "UObject/StrongObjectPtr.h"

struct FMassEntityManager;
struct FWalkOnlyHierarchyMetadata;
struct FIntervalEncodedHierarchyMetadata;

namespace UE::Editor::DataStorage
{
	class FEnvironment;
	class FTableManager;

	namespace Queries
	{
		struct FRelationToCreate;
		struct FRelationToLeave;
	}

	/** The participants of a destroyed relation that get the relation type's changed column. */
	enum class EStampParticipants : uint8
	{
		None = 0,
		Subject = 1 << 0,
		Object = 1 << 1,
		Both = Subject | Object
	};
	ENUM_CLASS_FLAGS(EStampParticipants);

	/** Maps TEDS relation types to their underlying Mass representation. */
	class FTedsRelationAdapter final
	{
	public:
		FTedsRelationAdapter() = default;
		~FTedsRelationAdapter() = default;

		// Non-copyable
		FTedsRelationAdapter(const FTedsRelationAdapter&) = delete;
		FTedsRelationAdapter& operator=(const FTedsRelationAdapter&) = delete;

		/** Register a new relation type. Returns the handle, or InvalidRelationTypeHandle on failure. */
		RelationTypeHandle RegisterRelationType(
			FMassEntityManager& EntityManager,
			FTableManager& TableManager,
			const FRelationRegistrationParams& Params);

		/** Find a relation type by name. Returns InvalidRelationTypeHandle if not found. */
		RelationTypeHandle FindRelationType(const FName& Name) const;

		bool IsValidRelationType(RelationTypeHandle Type) const;
		const FTedsRelationTraits* GetTraits(RelationTypeHandle Type) const;
		UE::Mass::FTypeHandle GetMassHandle(RelationTypeHandle TedsHandle) const;
		FName GetTypeName(RelationTypeHandle Type) const;
		bool IsHierarchical(RelationTypeHandle Type) const;
		/** True when a Subject can only have a single Object, so the type is tree-shaped. */
		bool HasExclusiveObject(RelationTypeHandle Type) const;
		const UScriptStruct* GetRelationTag(RelationTypeHandle Type) const;
		const UScriptStruct* GetSubjectChangedColumn(RelationTypeHandle Type) const;
		const UScriptStruct* GetObjectChangedColumn(RelationTypeHandle Type) const;
		void SetChangedColumns(RelationTypeHandle Type, const UScriptStruct* SubjectChanged, const UScriptStruct* ObjectChanged);
		bool HasMassRelationData(RelationTypeHandle Type) const;
		void SetHasMassRelationData(RelationTypeHandle Type);
		void ListTypes(TFunctionRef<void(RelationTypeHandle, const FName&)> Callback) const;

		/**
		 * Creates a relation between Subject and Object and returns its relation row. Returns InvalidRowHandle if either row isn't
		 * assigned, they're the same row, or an exclusive slot is already taken. The hierarchy metadata and the changed columns are
		 * written through Provider.
		 */
		RowHandle CreateRelation(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject,
			RowHandle Object);

		/** How CreateRelations sets up the participants and the relation rows. */
		struct FCreationParams
		{
			/** Columns every new relation row is created with. The data is copied, so it can be used again afterwards. */
			TConstArrayView<FColumnCreationInfo> RelationRowDataColumns;
			TConstArrayView<const UScriptStruct*> RelationRowZeroInitColumns;
		};

		/**
		 * Creates a relation for each pair of a subject and an object, where either side can be a single row that's shared by every pair.
		 * For an exclusive type a new pair replaces the one that holds the slot. The relation rows are written to OutRelationRows if
		 * given.
		 */
		void CreateRelations(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type, TConstArrayView<RowHandle> Subjects,
			TConstArrayView<RowHandle> Objects, const FCreationParams& Params, TArray<RowHandle>* OutRelationRows);

		/**
		 * Creates the relations ChangeColumns recorded between the rows and each entry's other row. The rows got the relation's tag and
		 * changed column with the column changes applied before this, so the other row is given them here. An existing pair is kept and
		 * gets the relation row columns as well. Rows that aren't assigned are skipped.
		 */
		void CreateRelations(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<RowHandle> Rows,
			TConstArrayView<Queries::FRelationToCreate> Relations);

		/**
		 * Destroys the relation between Subject and Object and stamps the changed columns of both participants. Returns false if there
		 * wasn't one.
		 */
		bool DestroyRelation(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject,
			RowHandle Object);

		/** A row that gets a changed column. */
		struct FRowStamp
		{
			RowHandle Row;
			const UScriptStruct* Column;
		};
		/** Grows into the mem stack, so it must not outlive the caller's FMemMark. */
		using FRowStamps = TArray<FRowStamp, TInlineAllocator<8, TMemStackAllocator<>>>;

		/**
		 * Destroys the rows' relations that each entry describes, in one batch per relation type, for ChangeColumns. It applies the
		 * rows' own changed columns with their other column changes, so those go to OutLeaveStamps, one for each role a row had a pair
		 * in, and only the other participants are stamped here. Also works for rows that were removed in the meantime. The caller has
		 * to hold an FMemMark, as OutLeaveStamps grows into the mem stack.
		 */
		void LeaveRelations(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<RowHandle> Rows,
			TConstArrayView<Queries::FRelationToLeave> Relations, FRowStamps& OutLeaveStamps);

		/**
		 * Sorts Stamps and calls Callback once per changed column with the rows that get it, sorted and each row once. The rows are only
		 * valid during the call. The caller has to hold an FMemMark.
		 */
		static void ForEachStampedColumn(FRowStamps& Stamps,
			TFunctionRef<void(const UScriptStruct* Column, FRowHandleArrayView Rows)> Callback);

		/** A pair a leave destroys, and the participants that get their changed column for it. */
		struct FPairToDestroy
		{
			RelationTypeHandle Type = InvalidRelationTypeHandle;
			RowHandle Subject = InvalidRowHandle;
			RowHandle Object = InvalidRowHandle;
			EStampParticipants Stamp = EStampParticipants::None;
			/** The pair's relation row when the caller has it, which saves looking the pair up. */
			RowHandle RelationRow = InvalidRowHandle;
		};

		/** A relation a staged scope creates for one of its rows. */
		struct FStagedCreation
		{
			RowHandle Row = InvalidRowHandle;
			const Queries::FRelationToCreate* Relation = nullptr;
		};

		/**
		 * The relation changes of the staged scopes, combined by PrepareStagedRelationChanges. Lives on the mem stack, so the caller keeps
		 * an FMemMark open until ApplyStagedCreations has used it.
		 */
		struct FPreparedRelationChanges
		{
			/** Sorted by type, subject and object, each pair once. */
			TConstArrayView<FPairToDestroy> PairsToDestroy;
			/** Sorted so creations of the same relation are next to each other. */
			TConstArrayView<FStagedCreation> Creations;
		};

		/**
		 * Combines the relation changes of the staged scopes. Each row's own changes are combined first, so a later change on a row wins
		 * over an earlier one. PendingCreations are the creations an earlier round of the same flush prepared, which haven't been
		 * applied yet and count as staged before Records. The pairs the leaves destroy are looked up here.
		 */
		FPreparedRelationChanges PrepareStagedRelationChanges(FEnvironment& Environment, ICoreProvider& Provider,
			TConstArrayView<Queries::FStagedColumnRegistry::FStagedRelationRecord> Records,
			TConstArrayView<FStagedCreation> PendingCreations);

		/**
		 * Destroys the pairs the prepared leaves look up, before the staged column changes are applied. The participants that don't leave
		 * get their changed column. The rows that left a pair get theirs in OutLeaveStamps instead, for the caller to stage with their
		 * other column changes. Every pair is destroyed before any relation is created, so a leave never removes a pair that another row
		 * staged in the same flush. The caller has to hold an FMemMark, as OutLeaveStamps grows into the mem stack.
		 */
		void ApplyStagedLeaves(FEnvironment& Environment, ICoreProvider& Provider, const FPreparedRelationChanges& Changes,
			FRowStamps& OutLeaveStamps);

		/**
		 * Creates the prepared relations once the staged column changes are applied, so the rows have the relation's tag by then. Rows
		 * that create the same relation do so in one batch.
		 */
		void ApplyStagedCreations(FEnvironment& Environment, ICoreProvider& Provider, const FPreparedRelationChanges& Changes);

	private:
		using FPairsToDestroy = TArray<FPairToDestroy, TInlineAllocator<8, TMemStackAllocator<>>>;

		/**
		 * Rows that get a relation type's changed columns, collected so each column is added to all of them in one change. The arrays grow
		 * into the mem stack, so they must not outlive the caller's FMemMark.
		 */
		struct FRowsToStamp
		{
			TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>> Subjects;
			TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>> Objects;
		};

		/**
		 * Adds Type's changed columns to the rows in RowsToStamp, each column in one change. Sorts the arrays, which grow into the mem
		 * stack, so the caller has to hold an FMemMark.
		 */
		void StampParticipants(ICoreProvider& Provider, RelationTypeHandle Type, FRowsToStamp& RowsToStamp) const;

		/**
		 * Destroys the relation between Subject and Object and adds the participants that Stamp asks for to OutRowsToStamp, for the
		 * caller to stamp. The caller has to hold an FMemMark. Returns false if there wasn't one.
		 */
		bool DestroyRelation(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject,
			RowHandle Object, EStampParticipants Stamp, FRowsToStamp& OutRowsToStamp);

		/**
		 * Adds the pairs of Relation that Rows leave to OutPairs. The rows themselves aren't asked to be stamped, which is how DestroyPairs
		 * tells them apart as the rows that left the pair.
		 */
		void CollectPairsToLeave(FMassEntityManager& EntityManager, TConstArrayView<RowHandle> Rows,
			const Queries::FRelationToLeave& Relation, FPairsToDestroy& OutPairs) const;

		/**
		 * Destroys Pairs, which have to be sorted and merged, in one batch per relation type, and returns how many existed. The
		 * participants each pair asks for get their changed column, each column in one change per type. With OutRowsToStamp they're
		 * added to it instead, which only works when every pair has the same type. With OutLeaveStamps the participants a pair doesn't
		 * ask for are the rows that left it, and they're added to it with their changed column. Needs an FMemMark from the caller, as its
		 * arrays and both outputs grow into the mem stack.
		 */
		int32 DestroyPairs(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<FPairToDestroy> Pairs,
			FRowsToStamp* OutRowsToStamp, FRowStamps* OutLeaveStamps);

		void CreateRelationForRows(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<RowHandle> Rows,
			const Queries::FRelationToCreate& Relation);

		/** Has Mass set up its data for the type if that hasn't happened yet. */
		void EnsureMassRelationData(FMassEntityManager& EntityManager, RelationTypeHandle Type);

		struct FRegisteredType
		{
			FName Name;
			FTedsRelationTraits TedsTraits;
			UE::Mass::FTypeHandle MassHandle;
			TStrongObjectPtr<UScriptStruct> DynamicRelationTag;
			bool bHasMassRelationData = false;
			const UScriptStruct* SubjectChangedColumn = nullptr;
			const UScriptStruct* ObjectChangedColumn = nullptr;
		};

		TArray<FRegisteredType> RegisteredTypes;
		TMap<FName, RelationTypeHandle> NameToHandle;
	};

	/** Manages hierarchy metadata (depth, root, interval encoding) for hierarchical relation types. */
	class FTedsHierarchicalRelationManager final
	{
	public:
		FTedsHierarchicalRelationManager() = default;

		/** Initialize hierarchy metadata for a newly created relation row. */
		void InitializeHierarchyMetadata(
			ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle RelationRow,
			RowHandle Subject,
			RowHandle Object);

		/**
		 * Clean up hierarchy metadata when a relation is destroyed. Call only after the relation was actually destroyed.
		 * Detaching a row that has descendants renumbers them as a tree of their own. A Subject that still has another object keeps
		 * its metadata through the relation to that object.
		 */
		void RemoveHierarchyMetadata(ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject, RowHandle Object);

		/**
		 * Clean up hierarchy metadata for a relation row that was destroyed by any path, including the destruction policy of a removed
		 * participant row. Leaves Subject's metadata alone when Subject no longer maps to RelationRow. Releases the range of a root
		 * Object that has no children left.
		 */
		void HandleRelationRowRemoved(
			ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject, RowHandle Object, RowHandle RelationRow);

		/**
		 * Check if Descendant reaches Ancestor by walking the object edges. Works on any relation type.
		 * Pass bExclusiveObject for tree-shaped types: only those use the interval fast path, and reaching a row twice can only mean a cycle.
		 */
		bool IsDescendantOf(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Descendant,
			RowHandle Ancestor,
			bool bIncludeSelf,
			bool bExclusiveObject) const;

		/** IsDescendantOf overload for use inside query contexts (reads Mass fragments directly). */
		bool IsDescendantOf(
			FMassEntityManager& EntityManager,
			const FTedsRelationAdapter& RelationAdapter,
			RelationTypeHandle Type,
			RowHandle Descendant,
			RowHandle Ancestor,
			bool bIncludeSelf = false) const;

		/** Get the root of the hierarchy containing the given row. */
		RowHandle GetHierarchyRoot(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Row) const;

		/** Get the depth of a row in its hierarchy. Roots are depth 0. */
		int32 GetHierarchyDepth(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Row) const;

		/**
		 * Get all unique descendants of a row by walking the subject edges.
		 * Pass bAssertOnRevisit for tree-shaped types, where reaching a row twice can only mean a cycle.
		 */
		void GetDescendants(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Row,
			bool bAssertOnRevisit,
			TArray<RowHandle>& OutDescendants) const;

		/** Get all ancestors of a row, ordered parent to root. */
		void GetAncestors(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Row,
			TArray<RowHandle>& OutAncestors) const;

		/**
		 * Traverse all unique descendants depth-first by walking the subject edges.
		 * Pass bAssertOnRevisit for tree-shaped types, where reaching a row twice can only mean a cycle.
		 */
		void TraverseDescendants(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Row,
			bool bAssertOnRevisit,
			ICoreProvider::FRelationTraversalCallback Callback,
			ICoreProvider::ETraversalOrder Order = ICoreProvider::ETraversalOrder::PreOrder,
			int32 MaxDepth = TNumericLimits<int32>::Max()) const;

		/** Schedule interval rebalancing for this type at the next ProcessRebalancing call. */
		void MarkForRebalance(RelationTypeHandle Type);

		/** Rebalance intervals for all marked types. Called at frame end. */
		void ProcessRebalancing(ICoreProvider& Provider);

		/**
		 * Register the hierarchy mode and initial gap for a relation type, whether a row can have only one object, and the tag its
		 * relation rows carry.
		 */
		void RegisterHierarchyMode(
			RelationTypeHandle Type, EHierarchyMode Mode, int64 InitialGap, bool bExclusiveObject, const UScriptStruct* RelationTag);

		/** Returns true only the first time it's called for Mode, so the removal observer of that mode's metadata column is registered once. */
		bool ClaimRemovalObserver(EHierarchyMode Mode);

		struct FTypeTag
		{
			const UScriptStruct* Tag = nullptr;
			RelationTypeHandle Type = InvalidRelationTypeHandle;
		};

		/** Relation tags of every hierarchical type of Mode, in registration order. */
		TConstArrayView<FTypeTag> GetTypeTags(EHierarchyMode Mode) const;

	private:
		RowHandle FindRelationRow(RelationTypeHandle Type, RowHandle Subject) const;

		// Metadata accessors that dispatch based on the hierarchy mode (WalkOnly vs IntervalEncoded).
		int32 ReadDepth(const ICoreProvider& Provider, RelationTypeHandle Type, RowHandle RelationRow) const;
		RowHandle ReadRoot(const ICoreProvider& Provider, RelationTypeHandle Type, RowHandle RelationRow) const;
		const FIntervalEncodedHierarchyMetadata* ReadIntervalMetadata(const ICoreProvider& Provider, RowHandle RelationRow) const;
		FIntervalEncodedHierarchyMetadata* ReadIntervalMetadataMutable(ICoreProvider& Provider, RowHandle RelationRow) const;
		FWalkOnlyHierarchyMetadata* ReadWalkOnlyMetadataMutable(ICoreProvider& Provider, RowHandle RelationRow) const;

		int32 CountDescendants(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Row,
			bool bAssertOnRevisit) const;

		void TraversePreOrder(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle StartRow,
			int32 MaxDepth,
			bool bAssertOnRevisit,
			ICoreProvider::FRelationTraversalCallback& Callback) const;

		void TraversePostOrder(
			const ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle StartRow,
			int32 MaxDepth,
			bool bAssertOnRevisit,
			ICoreProvider::FRelationTraversalCallback& Callback) const;

		/**
		 * Assign interval [Left, Right] values to all nodes of the tree under the root Row via DFS, and record Row as their root and their depth below it.
		 * Returns the last assigned interval.
		 */
		int64 AssignIntervals(
			ICoreProvider& Provider,
			RelationTypeHandle Type,
			RowHandle Row,
			int64 StartInterval,
			int64 Gap);

		/** Interval range reserved for the tree under a root. The intervals of the root's descendants lie strictly inside it. */
		struct FRootRange
		{
			int64 Left = 0;
			int64 Right = 0;
		};

		/** Return the range of the tree under Root, reserving one after all existing ranges when Root has none yet. */
		FRootRange FindOrAddRootRange(RelationTypeHandle Type, RowHandle Root, int64 InitialGap);

		// (RelationType, SubjectRow) -> RelationRow lookup for hierarchy metadata.
		TMap<RelationTypeHandle, TMap<RowHandle, RowHandle>> SubjectToRelationRow;

		struct FTypeRootRanges
		{
			TMap<RowHandle, FRootRange> Ranges;
			// Right end of the last reserved range, where the range of the next new root starts.
			int64 NextRangeStart = 0;
		};
		// Roots have no relation row to hold an interval, so the ranges of their trees are tracked per type here.
		TMap<RelationTypeHandle, FTypeRootRanges> RootRanges;

		struct FHierarchySettings
		{
			EHierarchyMode Mode = EHierarchyMode::Disabled;
			int64 InitialGap = 1000;
			// Copy of the relation type's Object.bExclusive, set once at registration, so the manager doesn't need the adapter.
			bool bExclusiveObject = false;
		};
		TMap<RelationTypeHandle, FHierarchySettings> TypeSettings;

		// The relation tag of every hierarchical type per mode, so a removal observer can tell which type a table holds.
		TArray<FTypeTag> WalkOnlyTypeTags;
		TArray<FTypeTag> IntervalEncodedTypeTags;
		bool bWalkOnlyRemovalObserverClaimed = false;
		bool bIntervalEncodedRemovalObserverClaimed = false;

		/**
		 * Map Subject to its relation with another object than RemovedObject. When it has none left, drop the mapping and renumber
		 * Subject's descendants as a tree of their own.
		 */
		void RemapOrDetachSubject(
			ICoreProvider& Provider, RelationTypeHandle Type, TMap<RowHandle, RowHandle>& TypeMap, RowHandle Subject, RowHandle RemovedObject);

		/**
		 * Renumber the descendants of a row that lost its parent inside a new root range for that row. When the subtree doesn't fit,
		 * its rows walk the parent chain until the next rebalance.
		 */
		void RenumberDetachedSubtree(
			ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject, const FHierarchySettings* SettingsPtr);

		/**
		 * Give the descendants of a row that got a new parent the root and depth below it. Only descendants that are mapped through
		 * the row are updated, as one with another parent takes its root and depth from that one.
		 */
		void UpdateDescendantRootAndDepth(
			ICoreProvider& Provider, RelationTypeHandle Type, EHierarchyMode Mode, RowHandle Subject, RowHandle Root, int32 SubjectDepth);

		// Per-type interval version counters. Starts at 1; 0 means "never stamped" (always falls back to walk).
		TMap<RelationTypeHandle, uint32> TypeVersions;

		// Types queued for interval rebalancing at next ProcessRebalancing call.
		TSet<RelationTypeHandle> TypesNeedingRebalance;
	};

} // namespace UE::Editor::DataStorage
