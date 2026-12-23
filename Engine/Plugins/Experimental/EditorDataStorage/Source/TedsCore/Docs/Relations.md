# Relations and Hierarchies

Relations connect two rows with a typed edge. Use Relations for new code. The Hierarchy API
is the older parent-child system and its Legacy backend is deprecated.

## Why relation rows

A relation is stored as its own **relation row**, holding a Subject handle, an Object
handle, and a tag generated for the relation type. The participating rows are never
modified. Creating or destroying an edge causes no archetype change on Subject or Object.

That is the whole point of the design. The Legacy hierarchy backend stored the adjacency
list as columns on the participant rows, so every parent or child change churned their
archetypes.

TEDS Relations wraps the Mass Entity relations system (`FMassRelationManager`). It
deliberately does not use Mass' persistent-tag role feature, so participant rows receive no
persistent columns from the Mass layer.

## Registering a relation type

```cpp
struct FRelationRegistrationParams
{
    FName Name;
    FTedsRelationTraits Traits;          // Subject/Object role config + HierarchyMode
    bool bEnableSubjectChangedColumn;    // transient change tag on Subject rows
    bool bEnableObjectChangedColumn;     // transient change tag on Object rows
};

struct FTedsRelationTraits
{
    FTedsRelationRoleTraits Subject;     // bExclusive, EDestructionPolicy
    FTedsRelationRoleTraits Object;
    EHierarchyMode HierarchyMode;        // Disabled | WalkOnly | IntervalEncoded
    int64 IntervalGap = 1000;
};
```

`EDestructionPolicy` decides what happens to the other participant when one side goes away:
`CleanUp` removes the relation, `Cascade` destroys the other row, `Orphan` leaves it.

Set `Subject.bExclusive` or `Object.bExclusive` to limit a role to a single edge. One parent
per child is `Object.bExclusive = true`.

## Relations in a table's composition

The first time a row joins a relation type, as Subject or Object, it gets that type's tag,
which moves it to another table. A table whose rows almost always join a relation can list
it next to its columns with `TRelation`.

A relation with a compile-time name is a template argument, in any position among the
columns and tags:

```cpp
using FChildOf = TRelation<ERelationMatch::IsIn, "ChildOf">;

// Only a relation.
Storage.RegisterTable<FChildOf>("MyTable");
// Mixed with columns and tags, in any order.
Storage.RegisterTable<FMyColumn, FChildOf, FMyTag>("MyTable");
Storage.RegisterTable<FChildOf, FMyColumn>("MyTable");
// Several relations.
Storage.RegisterTable<FMyColumn, FChildOf, TRelation<ERelationMatch::IsIn, "OwnedBy">>("MyTable");
// With options, which always come last.
Storage.RegisterTable<FMyColumn, FChildOf>("MyTable", FTableRegistrationOptions{ .SourceTable = BaseTable });
```

A relation that's only known at runtime, by handle or by name, goes in a list after the
table name. It combines with template arguments for columns and compile-time relations:

```cpp
// By handle or by name.
Storage.RegisterTable<FMyColumn>("MyTable", { TRelation(ChildOfType) });
Storage.RegisterTable<FMyColumn>("MyTable", { TRelation(FName("ChildOf")) });
// Mixed with a compile-time relation, with options last.
Storage.RegisterTable<FMyColumn, FChildOf>("MyTable", { TRelation(OwnedByType) }, Options);
```

Rows of that table, and of any table derived from it, are created with the tag in place, so
joining the relation moves nothing. The relation type has to be registered before the table.

The tag doesn't mean the row has a relation. A row that never joined has it too. Always ask
through the relation API (`HasRelation`, `HasRelationSubjects`, `GetRelationObjects` and the
rest), never by testing for the tag. A query on the relation's table by name matches every
row of such a table for the same reason.

Use it for tables whose rows nearly all take part. Removing a row of the table runs the
relation type's destruction handling even when the row never joined, which costs a lookup
to find out there's nothing to clean up.

## Relations in ChangeColumns

`ChangeColumns` treats a relation the same way it treats a tag, so a row that's about to
join a relation can get its tag in the same move as its other column changes. It works
for a single row, several rows, a builder scope and a staged builder scope, from the
direct API and from query callbacks.

```cpp
using FChildOf = TRelation<ERelationMatch::IsIn, "ChildOf">;

// A compile-time relation, mixed with columns and tags.
Context.ChangeColumns(Row).AddZeroed<FMyColumn, FChildOf>().Commit();
// A relation only known at runtime, by handle or by name.
Context.ChangeColumns(Row).AddZeroed(TRelation(ChildOfType)).Commit();
Context.ChangeColumns(Rows).Remove(TRelation(FName("ChildOf"))).Commit();
```

Adding an `IsIn` relation only adds its tag. As with a table that lists the relation, the row
doesn't take part until a relation is created for it. The relation type has to be
registered first.

Removing an `IsIn` relation takes the row out of every relation of that type, as subject and as
object, and then removes the tag. The other rows in those relations are kept. Without
that step the tag would be gone while the relation still pointed at the row, and the
relation's cleanup would no longer run when the row is removed. The relations always go
before the tag is removed. From the direct API that's immediate. From a query callback it
happens when the phase is flushed, and from a staged scope when the phase or call is
flushed, before the staged column changes. Leaving also works for a row that was removed in
the meantime. Removing a relation type that isn't registered does nothing.

### Relations to another row

`SubjectOf` and `ObjectOf` name the other row, so `ChangeColumns` also creates the
relation. Each target row becomes a subject or an object of that row. Several relations
can be added in one chain, next to columns, and in a batch every target row is related to
the same other row.

```cpp
Context.ChangeColumns(Children)
    .AddZeroed(TRelation<ERelationMatch::SubjectOf>(ChildOfType, Parent))
    .AddZeroed(TRelation<ERelationMatch::ObjectOf>(FName("GrantsRead"), Scope))
    .AddZeroed<FSelectedTag>()
    .Commit();
```

The tags and the changed columns are added to the target rows with the other column
changes, so creating the relations usually doesn't move the target rows again. Two cases
still move them. Rows of a hierarchical relation type are grouped by their depth when the
relations are created, and a target row that lost the tag to a removal in the same change
gets it back then. The other row gets
the tag and its changed column when the relations are created, once a target row takes
part. Every operation runs in the same order: the relations to leave are left, the target
rows' columns are changed and the relations to create are created. From the direct API
that happens right away. From a query callback the whole operation is one command, applied
when the phase is flushed.

From a staged scope it happens when the phase or call is flushed. The other row's tag is
staged at the flush, so it merges with whatever is staged on that row. Relation changes from
staged scopes are combined per row first, so a row's later change wins over its earlier
one. Then every staged leave is applied, then the staged column changes and after that
every staged creation. So a leave never removes a pair that another row staged in the same
flush. Rows that create the same relation, such as many rows getting the same parent, are
created as one batch. Rows that stage a pair for the same exclusive slot, or that all become
parents of the same row in a hierarchical relation type, are created one at a time instead.
One of them gets the exclusive slot, and each of them becomes a parent. Like staged columns,
changes staged on different threads have no defined order between them. Changes that both
rows of a pair stage for it have no defined order between them either.

- A pair that already exists is kept. It may still get its changed columns.
- A pair of a row with itself is skipped and reported.
- A pair with a row that isn't assigned, for example one removed before the flush, is skipped.
  The target rows still get the tag and their changed column with their column change.
- For an exclusive relation type the new pair replaces the one that holds the slot, and the
  row that lost the pair gets its changed column.
- From the direct API and a query callback, a batch whose target rows would compete for an
  exclusive slot of the other row, or would all become its parents in a hierarchical relation
  type, is refused as a whole and reported. The existing pair is kept and none of the batch's
  pairs is created, but the target rows still get the tag with their column change and the
  other row still gets the tag and its changed column.

`OnRelationRow()` straight after a pair adds columns to its relation rows, new or
existing ones. New relation rows are created with them. Only `Add*` calls can follow, and
the clause ends with `CommitRelationRow()`, which continues the chain on the target rows.

```cpp
Context.ChangeColumns(Children)
    .AddZeroed(TRelation<ERelationMatch::SubjectOf>(ChildOfType, Parent))
        .OnRelationRow()
            .AddData(FWeight{ .Value = 2.0f })
        .CommitRelationRow()
    .AddZeroed<FSelectedTag>()
    .Commit();
```

This is meant to replace `CreateRelation` and `BatchCreateRelations` over time.

### Removing part of a relation

| Form | Leaves | Tag |
|---|---|---|
| `Remove(TRelation(ChildOf))`, `Remove<TRelation<ERelationMatch::IsIn, "ChildOf">>()` | every relation of the type, in either role | removed |
| `Remove(TRelation<ERelationMatch::SubjectOf>(ChildOf, Parent))` | the pair with `Parent` as the object | kept |
| `Remove(TRelation<ERelationMatch::ObjectOf>(ChildOf, Child))` | the pair with `Child` as the subject | kept |
| `Remove(TRelation<ERelationMatch::HasObjects>(ChildOf))` | every relation where the row is the subject | kept |
| `Remove(TRelation<ERelationMatch::HasSubjects>(ChildOf))` | every relation where the row is the object | kept |

`HasObjects` and `HasSubjects` also work as template arguments with a compile-time name.
Only `IsIn` removes the tag, since the other forms can leave the row in the relation
through its other role. `DescendantOf` and `AncestorOf` describe a query and can't be
used to change columns. A tag can't be added and removed in the same operation, for
instance by removing `IsIn` and adding a pair of the same type.

Leaving relations stamps the changed columns of the roles the target rows had a pair in, with
the other column changes. The other participants get their changed columns when the pairs are
destroyed.

This needs the `RelationInfo` capability, which the direct API and query callbacks have.

## Hierarchy modes

With `HierarchyMode` set to anything but `Disabled`, TEDS adds metadata to each relation
row.

- **`WalkOnly`** adds `Depth` from the root and the `Root` handle.
- **`IntervalEncoded`** adds those plus a nested-set interval (`IntervalLeft`,
  `IntervalRight`) and an `IntervalVersion`. This buys O(1) `IsDescendantOf`, falling back
  to an O(depth) walk when the version is stale. Intervals rebalance automatically at frame
  end when the tree changes. This is the recommended mode.

The initial gap between nodes defaults to 1000, configurable via
`FTedsRelationTraits::IntervalGap`.

## Change detection

Only optional, frame-scoped tags land on participant rows, and only if you ask for them:

- `bEnableSubjectChangedColumn` stamps the Subject when a relation is created or destroyed.
  Retrieve the type with `GetRelationSubjectChangedColumn()`.
- `bEnableObjectChangedColumn` does the same for the Object.

Both are removed at frame end. Watch them with `FObserver::OnAdd`, or with a processor
using `Where(TColumn(col))`.

An `FObserver::OnAdd` observer of a changed column runs once the pairs of its change exist.
The exception is a change that also removes a column with an `FObserver::OnRemove` observer.
That observer runs right away, and the held `OnAdd` observers run before it, so they can run
before the pairs of the change exist.

## Query surface

**Instances:** `ChangeColumns` with a `TRelation` that names another row, see "Relations to
another row", or `CreateRelation`, `BatchCreateRelations` and `DestroyRelation`. Then
`HasRelation`, `HasRelationObject`, `HasRelationSubject`.

**Basic traversal:** `GetRelationObjects` / `GetRelationSubjects` for all edges, the
singular `GetRelationObject` / `GetRelationSubject` for exclusive roles, and
`ForEachRelationObject` / `ForEachRelationSubject` to iterate without a `TArray`
allocation.

**Descendant walks, any relation type:** `GetDescendants`, `TraverseDescendants` (DFS, pre- or
post-order, depth-capped), and `ComputeDescendantCount`. They only follow Subject edges. On a
many-to-many type a row reachable through several objects is visited once, at the depth of the
path that reached it first; a revisit is only flagged as a cycle when the Object role is
exclusive.

**Descendant checks, any relation type:** `IsDescendantOf` and `IsAncestorOf`, also available as
query predicates. They follow every Object edge upward, so on a many-to-many type a row reachable
through several objects is expanded once; a revisit is only flagged as a cycle when the Object role
is exclusive. `IntervalEncoded` types with an exclusive Object role answer in O(1) while their
intervals are fresh and fall back to the walk otherwise; intervals describe one parent per row, so
non-exclusive types always walk.

**Hierarchical, requires `HierarchyMode != Disabled`:** `GetHierarchyRoot`, `GetHierarchyDepth`,
`GetAncestors`, and `TraverseAncestors` (early-exit). Unlike the walks above, these follow a single
Object edge per row, so on a many-to-many type they only see one of the paths upwards.

`ComputeDescendantCount` is not cached; it walks the subtree.

## The Hierarchy API

Two backends:

- **`EBackend::Legacy`** - deprecated. Stores an adjacency list as columns on entity rows,
  churning archetypes on every change.
- **`EBackend::Relations`** - a thin wrapper over Relations with
  `HierarchyMode=IntervalEncoded`. TEDS registers its relation types with Mass'
  `bGroupParticipantsByDepth` turned off, so a parent or child change does not move rows
  between per-depth archetypes.

Existing Hierarchy callers can switch backend with no call-site changes, which is the
low-risk first step:

```cpp
FHierarchyRegistrationParams Params;
Params.Name = TEXT("MyHierarchy");
Params.Backend = FHierarchyRegistrationParams::EBackend::Relations;
```

Four introspection calls return `nullptr` on the Relations backend: `GetChildTagType`,
`GetParentTagType`, `GetHierarchyDataColumnType`, and `CreateParentExtractionFunction`.
Replace tag-based change detection with `HasRelationSubject` / `HasRelationObject`, or with
the optional changed columns.

### Moving to raw Relations

| Hierarchy API | Relations API |
| --- | --- |
| `SetParentRow(H, Child, Parent)` | `ChangeColumns(Child).AddZeroed(TRelation<ERelationMatch::SubjectOf>(R, Parent)).Commit()` |
| `GetParentRow(H, Child)` | `GetRelationObject(R, Child)` |
| `HasChildren(H, Row)` | `HasRelationSubject(R, Row)` |
| `WalkDepthFirst(H, Row, Fn, Order)` | `TraverseDescendants(R, Row, Fn, Order)` |
| `IterateChildren(H, Row, Fn)` | `ForEachRelationSubject(R, Row, Fn)` |
| `GetParentChangedColumnType(H)` | `GetRelationSubjectChangedColumn(R)` |
| `ResolveHierarchy(H)` | no equivalent; see below |

### The one gap

`SetUnresolvedParent` registers a parent whose row does not exist in TEDS yet. TEDS retries
resolution each frame until the parent appears, then establishes the edge. Raw Relations has
no equivalent, because both rows must exist to create an edge.

Call sites depending on it should stay on the Hierarchy API with the Relations backend until
the row-ordering problem is solved at the source.

## Existing hierarchy users

The scope system, the table viewer and outliner tree model, and the widget purpose fallback
lookup are all built on named hierarchies. All use the Relations backend.

## See also

- `Scopes.md` - contextual data propagation over a named hierarchy.
- `Queries.md` - reading a related row from inside a callback requires a subquery.
