// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ObjectReferenceTools.h"

#include "TraceSession.h"

#include "Containers/BitArray.h"
#include "Containers/Map.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/PlatformTime.h"
#include "JsonDomBuilder.h"
#include "Misc/Char.h"
#include "Misc/StringBuilder.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Templates/UniquePtr.h"
#include "TraceServices/Model/ObjectContentRule.h"
#include "TraceServices/Model/ObjectProvider.h"
#include "TraceServices/Model/ObjectReferenceGraph.h"

namespace McpTools
{

namespace ObjectReferenceToolsPrivate
{

using TraceServices::EObjectGCInfoFlags;
using TraceServices::EObjectLiveness;
using TraceServices::EObjectWhatIfFlags;
using TraceServices::FObjectContentRule;
using TraceServices::FObjectInfo;
using TraceServices::FObjectLivenessResult;
using TraceServices::FObjectOwnerChains;
using TraceServices::FObjectReferenceGraph;
using TraceServices::IObjectSnapshot;
using TraceServices::IsLivenessSupported;

constexpr uint32 InvalidId = uint32(-1);
constexpr int32 MaxOuterDepth = 128;

FString MakeErrorJson(const FString& Message)
{
	return FJsonDomBuilder::FObject().Set(TEXT("error"), Message).ToString<TCondensedJsonPrintPolicy>();
}

/** Per-object facts derived from a snapshot: outermost package, class names, actor ancestry and ownership by a mount. */
class FSnapshotModel
{
public:
	explicit FSnapshotModel(const IObjectSnapshot& InSnapshot)
		: Snapshot(InSnapshot)
		, Objects(InSnapshot.GetObjectsArray())
	{
		const uint32 Num = uint32(Objects.Num());
		Outermost.Init(InvalidId, Num);
		for (uint32 Id = 0; Id < Num; ++Id)
		{
			if (IsValid(Id))
			{
				Outermost[Id] = ComputeOutermost(Id);
			}
		}
	}

	bool IsValid(uint32 Id) const { return Id < uint32(Objects.Num()) && Objects[Id].Id == Id; }
	const FObjectInfo& Get(uint32 Id) const { return Objects[Id]; }
	uint32 Num() const { return uint32(Objects.Num()); }
	const TCHAR* GetName(uint32 Id) const { return IsValid(Id) && Objects[Id].Name ? Objects[Id].Name : TEXT(""); }
	const TCHAR* GetClassName(uint32 Id) const { return IsValid(Id) ? GetName(Objects[Id].ClassId) : TEXT(""); }
	uint32 GetOutermost(uint32 Id) const { return Id < uint32(Outermost.Num()) ? Outermost[Id] : InvalidId; }
	/** Whether the object is directly in a package, as assets are. */
	bool IsTopLevel(uint32 Id) const { return IsValid(Id) && IsValid(Objects[Id].OuterId) && !IsValid(Objects[Objects[Id].OuterId].OuterId); }
	bool IsPermanent(uint32 Id) const { return Id < Snapshot.GetTracedObjectArrayNumPermanent(); }

	/** Package.TopLevel:Sub.Sub, the editor's object path format. */
	void BuildPath(uint32 Id, FStringBuilderBase& Out) const
	{
		uint32 Chain[MaxOuterDepth];
		int32 Depth = 0;
		for (uint32 Current = Id; IsValid(Current) && Depth < MaxOuterDepth; Current = Objects[Current].OuterId)
		{
			Chain[Depth++] = Current;
		}
		for (int32 Index = Depth - 1; Index >= 0; --Index)
		{
			if (Index < Depth - 1)
			{
				Out << (Index == Depth - 3 ? TEXT(":") : TEXT("."));
			}
			Out << GetName(Chain[Index]);
		}
	}

	FString GetPath(uint32 Id) const
	{
		TStringBuilder<512> Builder;
		BuildPath(Id, Builder);
		return FString(Builder.ToView());
	}

	const IObjectSnapshot& Snapshot;
	TConstArrayView<FObjectInfo> Objects;

private:
	uint32 ComputeOutermost(uint32 Id) const
	{
		uint32 Current = Id;
		for (int32 Depth = 0; Depth < MaxOuterDepth; ++Depth)
		{
			const uint32 Outer = Objects[Current].OuterId;
			if (!IsValid(Outer))
			{
				return Current;
			}
			Current = Outer;
		}
		return Current;
	}

	TArray<uint32> Outermost;
};

FString LabelName(const IObjectSnapshot& Snapshot, uint16 LabelId)
{
	switch (LabelId)
	{
	case FObjectReferenceGraph::ClassLabel: return TEXT("Class");
	case FObjectReferenceGraph::OuterLabel: return TEXT("Outer");
	case FObjectReferenceGraph::ClusterLabel: return TEXT("Cluster");
	default: break;
	}
	if (LabelId == 0)
	{
		return FString();
	}
	const TCHAR* Name = Snapshot.GetReferenceLabel(LabelId);
	return Name ? FString(Name) : FString(TEXT("?"));
}

FString NodeName(const FSnapshotModel& Model, const FObjectReferenceGraph& Graph, uint32 Node, bool bFullPath)
{
	if (Graph.IsExternalReferencerNode(Node))
	{
		const TCHAR* Name = Model.Snapshot.GetExternalReferencerName(Graph.GetExternalReferencerId(Node));
		return FString::Printf(TEXT("[FGCObject] %s"), Name ? Name : TEXT("?"));
	}
	return bFullPath ? Model.GetPath(Node) : FString(Model.GetName(Node));
}

/** Appends Value as a quoted CSV field, its quotes doubled: names made at runtime aren't checked for quotes or commas. */
void AppendCsvField(FStringBuilderBase& Out, FStringView Value)
{
	Out << TEXT('"');
	for (const TCHAR Char : Value)
	{
		if (Char == TEXT('"'))
		{
			Out << TEXT('"');
		}
		Out << Char;
	}
	Out << TEXT('"');
}

struct FBucket
{
	uint32 Count = 0;
	uint64 SystemBytes = 0;
	uint64 VideoBytes = 0;
	TMap<FString, TPair<uint32, uint64>> ByClass;
	TMap<uint32, uint64> ByPackage;

	void Add(const FSnapshotModel& Model, uint32 Id)
	{
		const FObjectInfo& Object = Model.Get(Id);
		++Count;
		SystemBytes += Object.SystemMemoryBytes;
		VideoBytes += Object.VideoMemoryBytes;
		const uint64 Bytes = Object.SystemMemoryBytes + Object.VideoMemoryBytes;
		TPair<uint32, uint64>& ClassEntry = ByClass.FindOrAdd(Model.GetClassName(Id));
		++ClassEntry.Key;
		ClassEntry.Value += Bytes;
		ByPackage.FindOrAdd(Model.GetOutermost(Id)) += Bytes;
	}

	FJsonDomBuilder::FObject ToJson(const FSnapshotModel& Model, int32 TopN) const
	{
		TArray<TPair<FString, TPair<uint32, uint64>>> Classes;
		for (const TPair<FString, TPair<uint32, uint64>>& Pair : ByClass)
		{
			Classes.Add(Pair);
		}
		Classes.Sort([](const TPair<FString, TPair<uint32, uint64>>& A, const TPair<FString, TPair<uint32, uint64>>& B) { return A.Value.Value > B.Value.Value; });
		FJsonDomBuilder::FArray ClassesJson;
		for (int32 Index = 0; Index < FMath::Min(TopN, Classes.Num()); ++Index)
		{
			ClassesJson.Add(FJsonDomBuilder::FObject()
				.Set(TEXT("class_name"), Classes[Index].Key)
				.Set(TEXT("count"), int64(Classes[Index].Value.Key))
				.Set(TEXT("bytes"), int64(Classes[Index].Value.Value)));
		}

		TArray<TPair<uint32, uint64>> Packages;
		for (const TPair<uint32, uint64>& Pair : ByPackage)
		{
			Packages.Add(Pair);
		}
		Packages.Sort([](const TPair<uint32, uint64>& A, const TPair<uint32, uint64>& B) { return A.Value > B.Value; });
		FJsonDomBuilder::FArray PackagesJson;
		for (int32 Index = 0; Index < FMath::Min(TopN, Packages.Num()); ++Index)
		{
			PackagesJson.Add(FJsonDomBuilder::FObject()
				.Set(TEXT("package"), FString(Model.GetName(Packages[Index].Key)))
				.Set(TEXT("bytes"), int64(Packages[Index].Value)));
		}

		return FJsonDomBuilder::FObject()
			.Set(TEXT("count"), int64(Count))
			.Set(TEXT("system_bytes"), int64(SystemBytes))
			.Set(TEXT("video_bytes"), int64(VideoBytes))
			.Set(TEXT("total_bytes"), int64(SystemBytes + VideoBytes))
			.Set(TEXT("top_classes"), ClassesJson)
			.Set(TEXT("top_packages"), PackagesJson);
	}
};

bool CheckSession(const FInsightsTraceSession& Session, FString& OutError)
{
	if (!Session.IsLoaded())
	{
		OutError = MakeErrorJson(TEXT("No trace loaded. Use trace_open first."));
		return false;
	}
	if (!Session.IsObjectsModeEnabled())
	{
		OutError = MakeErrorJson(TEXT("Trace was opened without object analysis. Call trace_open again with include_objects=true."));
		return false;
	}
	return true;
}

const TCHAR* NoReferencesError = TEXT("This snapshot has no references. Take it with obj.TraceSnapshot refs, or with Include References in the editor.");
const TCHAR* EditorCaptureError = TEXT("Liveness and what-if model a cooked game, and this trace comes from an editor, which keeps other objects alive (standalone assets, external packages) and names spawned actors like placed ones. Take the snapshot on a game or client.");

/** The owner prefix as the content rule's owned objects; empty when no prefix is given. */
TBitArray<> MakeOwnedObjects(const IObjectSnapshot& Snapshot, const FString& OwnerPrefix)
{
	if (OwnerPrefix.IsEmpty())
	{
		return TBitArray<>();
	}
	const FString Prefixes[] = { OwnerPrefix };
	return FObjectContentRule::MakeOwnedObjectsFromPackagePrefixes(Snapshot, Prefixes);
}

/** The export's liveness column. */
const TCHAR* GetLivenessColumnName(EObjectLiveness Liveness)
{
	switch (Liveness)
	{
	case EObjectLiveness::Permanent: return TEXT("permanent");
	case EObjectLiveness::PendingGC: return TEXT("unreachable");
	case EObjectLiveness::Content: return TEXT("content");
	case EObjectLiveness::HeldOnlyByContent: return TEXT("held_only_by_content");
	case EObjectLiveness::Reachable:
	case EObjectLiveness::HeldAnyway: return TEXT("held");
	default: return TEXT("");
	}
}

} // namespace ObjectReferenceToolsPrivate

using namespace ObjectReferenceToolsPrivate;

FString TraceObjectLiveness(const FInsightsTraceSession& Session, const FString& OwnerPrefix, int32 TopN, bool bIncludeOwned, bool bIncludeExternal, bool& bOutIsError)
{
	bOutIsError = false;
	FString Error;
	if (!CheckSession(Session, Error))
	{
		bOutIsError = true;
		return Error;
	}
	if (!IsLivenessSupported(*Session.GetAnalysisSession()))
	{
		bOutIsError = true;
		return MakeErrorJson(EditorCaptureError);
	}
	TopN = TopN > 0 ? TopN : 15;

	FString Result;
	const bool bHasSnapshot = Session.ReadLastObjectSnapshot([&Result, &bOutIsError, &OwnerPrefix, TopN, bIncludeOwned, bIncludeExternal](const IObjectSnapshot& Snapshot)
		{
			if (!Snapshot.HasReferences())
			{
				bOutIsError = true;
				Result = MakeErrorJson(NoReferencesError);
				return;
			}

			const double StartTime = FPlatformTime::Seconds();
			const FSnapshotModel Model(Snapshot);
			const FObjectReferenceGraph Graph(Snapshot);
			const double GraphSeconds = FPlatformTime::Seconds() - StartTime;

			FObjectLivenessResult Liveness = FObjectLivenessResult::ComputeReachability(Graph);
			const double ReachSeconds = FPlatformTime::Seconds() - StartTime - GraphSeconds;

			const FObjectOwnerChains OwnerChains(Snapshot);
			const FObjectContentRule ContentRule(Snapshot, MakeOwnedObjects(Snapshot, OwnerPrefix), bIncludeOwned ? &OwnerChains : nullptr);
			Liveness.ApplyContentRule(Graph, ContentRule);

			TArray<uint64> RetainedSystem;
			TArray<uint64> RetainedVideo;
			const double DominatorStart = FPlatformTime::Seconds();
			Graph.ComputeRetainedSizes(RetainedSystem, RetainedVideo);
			const double DominatorSeconds = FPlatformTime::Seconds() - DominatorStart;

			FBucket Buckets[uint32(EObjectLiveness::Count)];
			for (uint32 Id = 0; Id < Model.Num(); ++Id)
			{
				if (Model.IsValid(Id) && Id < uint32(Liveness.Liveness.Num()))
				{
					Buckets[uint32(Liveness.Liveness[Id])].Add(Model, Id);
				}
			}
			const auto BucketJson = [&Buckets, &Model, TopN](EObjectLiveness Bucket)
			{
				return Buckets[uint32(Bucket)].ToJson(Model, TopN);
			};

			uint32 NumRootSet = 0;
			uint32 NumRefCounted = 0;
			uint32 NumAsync = 0;
			uint32 NumNative = 0;
			uint32 NumLoaderImport = 0;
			uint32 NumClusterRoots = 0;
			uint32 NumClusterMembers = 0;
			for (const TraceServices::FObjectGCInfo& Info : Snapshot.GetGCInfos())
			{
				NumRootSet += EnumHasAnyFlags(Info.Flags, EObjectGCInfoFlags::RootSet);
				NumRefCounted += Info.RefCount != 0;
				NumAsync += EnumHasAnyFlags(Info.Flags, EObjectGCInfoFlags::Async);
				NumNative += EnumHasAnyFlags(Info.Flags, EObjectGCInfoFlags::Native);
				NumLoaderImport += EnumHasAnyFlags(Info.Flags, EObjectGCInfoFlags::LoaderImport);
				NumClusterRoots += Info.ClusterRootId == Info.ObjectId;
				NumClusterMembers += Info.ClusterRootId != InvalidId && Info.ClusterRootId != Info.ObjectId;
			}

			// The FGCObjects and the island's actors and assets that retain the most.
			const auto TopRetained = [&Model, &Graph, &RetainedSystem, &RetainedVideo, TopN](TFunctionRef<bool(uint32)> Filter)
			{
				TArray<uint32> Nodes;
				for (uint32 Node = 0; Node < Graph.GetNumNodes(); ++Node)
				{
					if ((RetainedSystem[Node] + RetainedVideo[Node]) > 0 && Filter(Node))
					{
						Nodes.Add(Node);
					}
				}
				Nodes.Sort([&RetainedSystem, &RetainedVideo](uint32 A, uint32 B) { return RetainedSystem[A] + RetainedVideo[A] > RetainedSystem[B] + RetainedVideo[B]; });
				FJsonDomBuilder::FArray Array;
				for (int32 Index = 0; Index < FMath::Min(TopN, Nodes.Num()); ++Index)
				{
					const uint32 Node = Nodes[Index];
					Array.Add(FJsonDomBuilder::FObject()
						.Set(TEXT("name"), NodeName(Model, Graph, Node, true))
						.Set(TEXT("class_name"), Graph.IsExternalReferencerNode(Node) ? FString(TEXT("FGCObject")) : FString(Model.GetClassName(Node)))
						.Set(TEXT("retained_system_bytes"), int64(RetainedSystem[Node]))
						.Set(TEXT("retained_video_bytes"), int64(RetainedVideo[Node])));
				}
				return Array;
			};

			const TraceServices::FObjectReferencesSummary Summary = Snapshot.GetReferencesSummary();
			FJsonDomBuilder::FObject Json;
			Json.Set(TEXT("snapshot_id"), int64(Snapshot.GetId()))
				.Set(TEXT("references"), FJsonDomBuilder::FObject()
					.Set(TEXT("runtime_seconds"), Summary.Seconds)
					.Set(TEXT("referencers"), int64(Summary.NumReferencers))
					.Set(TEXT("references"), int64(Summary.NumReferences))
					.Set(TEXT("references_to_permanent_objects_left_out"), int64(Summary.NumReferencesToPermanentObjects))
					.Set(TEXT("references_to_untraced_objects"), int64(Summary.NumReferencesToUntracedObjects))
					.Set(TEXT("referencers_skipped"), int64(Summary.NumReferencersSkipped))
					.Set(TEXT("fgcobjects"), int64(Summary.NumExternalReferencers))
					.Set(TEXT("labels"), int64(Summary.NumLabels))
					.Set(TEXT("graph_edges"), int64(Graph.GetNumEdges())))
				.Set(TEXT("roots"), FJsonDomBuilder::FObject()
					.Set(TEXT("total"), int64(Graph.GetNumRoots()))
					.Set(TEXT("root_set"), int64(NumRootSet))
					.Set(TEXT("ref_counted"), int64(NumRefCounted))
					.Set(TEXT("loading"), int64(NumAsync))
					.Set(TEXT("native"), int64(NumNative))
					.Set(TEXT("loader_import"), int64(NumLoaderImport))
					.Set(TEXT("fgcobjects"), int64(Graph.GetNumNodes() - Graph.GetNumObjectNodes()))
					.Set(TEXT("cluster_roots"), int64(NumClusterRoots))
					.Set(TEXT("cluster_members"), int64(NumClusterMembers)))
				.Set(TEXT("permanent"), BucketJson(EObjectLiveness::Permanent))
				.Set(TEXT("unreachable_pending_gc"), BucketJson(EObjectLiveness::PendingGC));
			if (!OwnerPrefix.IsEmpty())
			{
				Json.Set(TEXT("owner_prefix"), OwnerPrefix)
					.Set(TEXT("include_owned"), bIncludeOwned)
					.Set(TEXT("content_rule_resolved"), ContentRule.IsResolved());
			}
			if (ContentRule.IsResolved())
			{
				const TBitArray<>& Content = ContentRule.GetContent();
				Json.Set(TEXT("content"), BucketJson(EObjectLiveness::Content))
					.Set(TEXT("content_added_by_owner_chains"), int64(ContentRule.GetNumAddedByOwnerChains()))
					.Set(TEXT("held_only_by_content"), BucketJson(EObjectLiveness::HeldOnlyByContent))
					.Set(TEXT("held_anyway"), BucketJson(EObjectLiveness::HeldAnyway))
					.Set(TEXT("top_retaining_content_actors"), TopRetained([&Content, &OwnerChains](uint32 Node) { return Node < uint32(Content.Num()) && Content[Node] && OwnerChains.IsActor(Node); }))
					.Set(TEXT("top_retaining_content_objects"), TopRetained([&Content, &OwnerChains, &Model](uint32 Node) { return Node < uint32(Content.Num()) && Content[Node] && !OwnerChains.IsActor(Node) && Model.IsTopLevel(Node); }));
			}
			else
			{
				Json.Set(TEXT("reachable"), BucketJson(EObjectLiveness::Reachable));
			}
			Json.Set(TEXT("top_retaining_all"), TopRetained([&Graph, bIncludeExternal](uint32 Node) { return bIncludeExternal || !Graph.IsExternalReferencerNode(Node); }))
				.Set(TEXT("top_retaining_fgcobjects"), TopRetained([&Graph](uint32 Node) { return Graph.IsExternalReferencerNode(Node); }))
				.Set(TEXT("analysis_seconds"), FJsonDomBuilder::FObject()
					.Set(TEXT("graph"), GraphSeconds)
					.Set(TEXT("reachability"), ReachSeconds)
					.Set(TEXT("dominators"), DominatorSeconds)
					.Set(TEXT("total"), FPlatformTime::Seconds() - StartTime));
			Result = Json.ToString<TCondensedJsonPrintPolicy>();
		});

	if (!bHasSnapshot)
	{
		bOutIsError = true;
		return MakeErrorJson(TEXT("This trace contains no UObject snapshot."));
	}
	return Result;
}

FString TraceObjectReferences(const FInsightsTraceSession& Session, const FString& ObjectQuery, int32 TopN, bool& bOutIsError)
{
	bOutIsError = false;
	FString Error;
	if (!CheckSession(Session, Error))
	{
		bOutIsError = true;
		return Error;
	}
	if (ObjectQuery.IsEmpty())
	{
		bOutIsError = true;
		return MakeErrorJson(TEXT("object is required: an object name, or a path such as /Game/Props/SM_Crate.SM_Crate."));
	}
	TopN = TopN > 0 ? TopN : 20;

	FString Result;
	const bool bHasSnapshot = Session.ReadLastObjectSnapshot([&Result, &bOutIsError, &ObjectQuery, TopN](const IObjectSnapshot& Snapshot)
		{
			if (!Snapshot.HasReferences())
			{
				bOutIsError = true;
				Result = MakeErrorJson(NoReferencesError);
				return;
			}

			const FSnapshotModel Model(Snapshot);
			const bool bIsPath = ObjectQuery.Contains(TEXT("/"));
			TArray<uint32> Matches;
			for (uint32 Id = 0; Id < Model.Num() && Matches.Num() < 5; ++Id)
			{
				if (!Model.IsValid(Id))
				{
					continue;
				}
				if (bIsPath ? Model.GetPath(Id).Equals(ObjectQuery, ESearchCase::IgnoreCase) : FCString::Stricmp(Model.GetName(Id), *ObjectQuery) == 0)
				{
					Matches.Add(Id);
				}
			}
			if (Matches.IsEmpty())
			{
				bOutIsError = true;
				Result = MakeErrorJson(FString::Printf(TEXT("No object named '%s' in the snapshot."), *ObjectQuery));
				return;
			}

			const FObjectReferenceGraph Graph(Snapshot);
			TArray<uint64> RetainedSystem;
			TArray<uint64> RetainedVideo;
			Graph.ComputeRetainedSizes(RetainedSystem, RetainedVideo);

			const auto LinksToJson = [&Model, &Graph, &Snapshot, TopN](const TArray<FObjectReferenceGraph::FLink>& Links)
			{
				FJsonDomBuilder::FArray Array;
				for (int32 Index = 0; Index < FMath::Min(TopN, Links.Num()); ++Index)
				{
					const FObjectReferenceGraph::FLink& Link = Links[Index];
					Array.Add(FJsonDomBuilder::FObject()
						.Set(TEXT("name"), NodeName(Model, Graph, Link.NodeId, true))
						.Set(TEXT("class_name"), Graph.IsExternalReferencerNode(Link.NodeId) ? FString(TEXT("FGCObject")) : FString(Model.GetClassName(Link.NodeId)))
						.Set(TEXT("label"), LabelName(Snapshot, Link.LabelId)));
				}
				return Array;
			};

			FJsonDomBuilder::FArray MatchesJson;
			for (const uint32 Id : Matches)
			{
				TArray<FObjectReferenceGraph::FLink> Referencers;
				Graph.GetReferencers(Id, Referencers);
				TArray<FObjectReferenceGraph::FLink> References;
				Graph.GetReferences(Id, References);
				TArray<FObjectReferenceGraph::FLink> Chain;
				const bool bReachable = Graph.FindRootChain(Id, Chain);
				const uint32 ClusterRoot = Graph.GetClusterRoot(Id);

				FJsonDomBuilder::FArray ChainJson;
				for (const FObjectReferenceGraph::FLink& Link : Chain)
				{
					ChainJson.Add(FJsonDomBuilder::FObject()
						.Set(TEXT("name"), NodeName(Model, Graph, Link.NodeId, true))
						.Set(TEXT("class_name"), Graph.IsExternalReferencerNode(Link.NodeId) ? FString(TEXT("FGCObject")) : FString(Model.GetClassName(Link.NodeId)))
						.Set(TEXT("is_root"), Graph.IsRoot(Link.NodeId))
						.Set(TEXT("label_to_next"), LabelName(Snapshot, Link.LabelId)));
				}

				MatchesJson.Add(FJsonDomBuilder::FObject()
					.Set(TEXT("path"), Model.GetPath(Id))
					.Set(TEXT("class_name"), FString(Model.GetClassName(Id)))
					.Set(TEXT("permanent"), Model.IsPermanent(Id))
					.Set(TEXT("is_root"), Graph.IsRoot(Id))
					.Set(TEXT("system_bytes"), int64(Model.Get(Id).SystemMemoryBytes))
					.Set(TEXT("video_bytes"), int64(Model.Get(Id).VideoMemoryBytes))
					.Set(TEXT("retained_system_bytes"), int64(Id < uint32(RetainedSystem.Num()) ? RetainedSystem[Id] : 0))
					.Set(TEXT("retained_video_bytes"), int64(Id < uint32(RetainedVideo.Num()) ? RetainedVideo[Id] : 0))
					.Set(TEXT("cluster_root"), ClusterRoot != FObjectReferenceGraph::InvalidNode && ClusterRoot != Id ? NodeName(Model, Graph, ClusterRoot, true) : FString())
					.Set(TEXT("referencer_count"), int64(Referencers.Num()))
					.Set(TEXT("referencers"), LinksToJson(Referencers))
					.Set(TEXT("reference_count"), int64(References.Num()))
					.Set(TEXT("references"), LinksToJson(References))
					.Set(TEXT("reachable"), bReachable || Model.IsPermanent(Id))
					.Set(TEXT("root_chain"), ChainJson));
			}
			Result = FJsonDomBuilder::FObject().Set(TEXT("matches"), MatchesJson).ToString<TCondensedJsonPrintPolicy>();
		});

	if (!bHasSnapshot)
	{
		bOutIsError = true;
		return MakeErrorJson(TEXT("This trace contains no UObject snapshot."));
	}
	return Result;
}

FString TraceObjectWhatIf(const FInsightsTraceSession& Session, const FString& PathFilter, const FString& ClassFilter, EObjectWhatIfFlags Flags, int32 TopN, bool& bOutIsError)
{
	bOutIsError = false;
	FString Error;
	if (!CheckSession(Session, Error))
	{
		bOutIsError = true;
		return Error;
	}
	if (!IsLivenessSupported(*Session.GetAnalysisSession()))
	{
		bOutIsError = true;
		return MakeErrorJson(EditorCaptureError);
	}
	if (PathFilter.IsEmpty() && ClassFilter.IsEmpty())
	{
		bOutIsError = true;
		return MakeErrorJson(TEXT("Give path_filter, class_filter or both to select the objects to remove."));
	}
	TopN = TopN > 0 ? TopN : 15;

	FString Result;
	const bool bHasSnapshot = Session.ReadLastObjectSnapshot([&Result, &bOutIsError, &PathFilter, &ClassFilter, Flags, TopN](const IObjectSnapshot& Snapshot)
		{
			if (!Snapshot.HasReferences())
			{
				bOutIsError = true;
				Result = MakeErrorJson(NoReferencesError);
				return;
			}

			const FSnapshotModel Model(Snapshot);
			const FObjectReferenceGraph Graph(Snapshot);
			TArray<uint32> SelectedIds;
			TArray<FString> PathFilters;
			PathFilter.ParseIntoArray(PathFilters, TEXT("|"), true);
			TStringBuilder<512> Path;
			for (uint32 Id = 0; Id < Model.Num(); ++Id)
			{
				if (!Model.IsValid(Id) || Model.IsPermanent(Id))
				{
					continue;
				}
				if (!ClassFilter.IsEmpty() && !FCString::Strstr(Model.GetClassName(Id), *ClassFilter))
				{
					continue;
				}
				if (!PathFilter.IsEmpty())
				{
					Path.Reset();
					Model.BuildPath(Id, Path);
					const FStringView PathView = Path.ToView();
					if (!PathFilters.ContainsByPredicate([PathView](const FString& Filter) { return PathView.Contains(Filter); }))
					{
						continue;
					}
				}
				SelectedIds.Add(Id);
			}
			const FObjectOwnerChains OwnerChains(Snapshot);
			const TraceServices::FObjectWhatIfResult WhatIf = TraceServices::ComputeObjectWhatIf(Graph, OwnerChains, SelectedIds, Flags);

			FBucket Freed;
			FBucket FreedRemoved;
			for (TConstSetBitIterator<> It(WhatIf.Freed); It; ++It)
			{
				const uint32 Id = uint32(It.GetIndex());
				Freed.Add(Model, Id);
				if (WhatIf.Removed[Id])
				{
					FreedRemoved.Add(Model, Id);
				}
			}
			FJsonDomBuilder::FArray StillHeld;
			for (int32 Index = 0; Index < FMath::Min(TopN, WhatIf.StillHeld.Num()); ++Index)
			{
				const TPair<uint32, uint32>& Entry = WhatIf.StillHeld[Index];
				StillHeld.Add(FJsonDomBuilder::FObject()
					.Set(TEXT("name"), NodeName(Model, Graph, Entry.Key, true))
					.Set(TEXT("held_by"), Entry.Value != FObjectReferenceGraph::InvalidNode ? NodeName(Model, Graph, Entry.Value, true) : FString()));
			}

			const TraceServices::FObjectReferencesSummary Summary = Snapshot.GetReferencesSummary();
			Result = FJsonDomBuilder::FObject()
				.Set(TEXT("path_filter"), PathFilter)
				.Set(TEXT("class_filter"), ClassFilter)
				.Set(TEXT("include_inners"), EnumHasAnyFlags(Flags, EObjectWhatIfFlags::IncludeInners))
				.Set(TEXT("include_owned"), EnumHasAnyFlags(Flags, EObjectWhatIfFlags::IncludeOwned))
				.Set(TEXT("selected_objects"), int64(WhatIf.NumSelectedObjects))
				.Set(TEXT("removed_objects"), int64(WhatIf.NumRemovedObjects))
				.Set(TEXT("freed"), Freed.ToJson(Model, TopN))
				.Set(TEXT("freed_removed"), FreedRemoved.ToJson(Model, TopN))
				.Set(TEXT("still_loaded"), StillHeld)
				.Set(TEXT("referencers_skipped"), int64(Summary.NumReferencersSkipped))
				.Set(TEXT("references_to_untraced_objects"), int64(Summary.NumReferencesToUntracedObjects))
				.ToString<TCondensedJsonPrintPolicy>();
		});

	if (!bHasSnapshot)
	{
		bOutIsError = true;
		return MakeErrorJson(TEXT("This trace contains no UObject snapshot."));
	}
	return Result;
}

bool CanTraceObjectExport(const FInsightsTraceSession& Session, FString& OutError)
{
	if (!CheckSession(Session, OutError))
	{
		return false;
	}
	if (!Session.ReadLastObjectSnapshot([](const IObjectSnapshot&) {}))
	{
		OutError = MakeErrorJson(TEXT("This trace contains no UObject snapshot."));
		return false;
	}
	return true;
}

FString TraceObjectExport(const FInsightsTraceSession& Session, const FString& OutputPath, TUniquePtr<IFileHandle> OutputFile, const FString& OwnerPrefix, bool& bOutIsError)
{
	bOutIsError = false;
	FString Error;
	if (!CheckSession(Session, Error))
	{
		bOutIsError = true;
		return Error;
	}

	FString Result;
	const bool bLivenessSupported = IsLivenessSupported(*Session.GetAnalysisSession());
	const bool bHasSnapshot = Session.ReadLastObjectSnapshot([&Result, &bOutIsError, &OutputPath, &OutputFile, &OwnerPrefix, bLivenessSupported](const IObjectSnapshot& Snapshot)
		{
			const FSnapshotModel Model(Snapshot);
			const FObjectOwnerChains OwnerChains(Snapshot);
			const FObjectContentRule ContentRule(Snapshot, MakeOwnedObjects(Snapshot, OwnerPrefix), &OwnerChains);
			const TBitArray<>& Content = ContentRule.GetContent();
			const bool bHasReferences = Snapshot.HasReferences();
			FObjectLivenessResult Liveness;
			TArray<uint64> RetainedSystem;
			TArray<uint64> RetainedVideo;
			if (bHasReferences)
			{
				const FObjectReferenceGraph Graph(Snapshot);
				if (bLivenessSupported)
				{
					Liveness = FObjectLivenessResult::ComputeReachability(Graph);
					Liveness.ApplyContentRule(Graph, ContentRule);
				}
				Graph.ComputeRetainedSizes(RetainedSystem, RetainedVideo);
			}

			bool bWriteFailed = false;
			const auto WriteLine = [&OutputFile, &bWriteFailed](FStringView Line)
			{
				const FTCHARToUTF8 Utf8(Line.GetData(), Line.Len());
				static const uint8 Newline = '\n';
				bWriteFailed |= !OutputFile->Write(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length()) || !OutputFile->Write(&Newline, 1);
			};
			WriteLine(TEXTVIEW("id,path,class,outer_id,package,system_bytes,video_bytes,inclusive_system_bytes,inclusive_video_bytes,permanent,actor,content,liveness,retained_system_bytes,retained_video_bytes"));

			uint32 NumRows = 0;
			TStringBuilder<512> Path;
			TStringBuilder<1024> Line;
			for (uint32 Id = 0; Id < Model.Num(); ++Id)
			{
				if (!Model.IsValid(Id))
				{
					continue;
				}
				const FObjectInfo& Object = Model.Get(Id);
				const TCHAR* LivenessName = Model.IsPermanent(Id) ? TEXT("permanent") : TEXT("");
				if (bHasReferences && Id < uint32(Liveness.Liveness.Num()))
				{
					LivenessName = GetLivenessColumnName(Liveness.Liveness[Id]);
				}

				Path.Reset();
				Model.BuildPath(Id, Path);
				Line.Reset();
				Line << Id << TEXT(",");
				AppendCsvField(Line, Path.ToView());
				Line << TEXT(",");
				AppendCsvField(Line, Model.GetClassName(Id));
				Line << TEXT(",") << int64(Object.OuterId == InvalidId ? -1 : int64(Object.OuterId)) << TEXT(",");
				AppendCsvField(Line, Model.GetName(Model.GetOutermost(Id)));
				Line << TEXT(",")
					<< Object.SystemMemoryBytes << TEXT(",") << Object.VideoMemoryBytes << TEXT(",")
					<< Object.TotalSystemMemoryBytes << TEXT(",") << Object.TotalVideoMemoryBytes << TEXT(",")
					<< (Model.IsPermanent(Id) ? 1 : 0) << TEXT(",") << (OwnerChains.IsActor(Id) ? 1 : 0) << TEXT(",") << (Id < uint32(Content.Num()) && Content[Id] ? 1 : 0) << TEXT(",")
					<< LivenessName << TEXT(",")
					<< (Id < uint32(RetainedSystem.Num()) ? RetainedSystem[Id] : 0) << TEXT(",")
					<< (Id < uint32(RetainedVideo.Num()) ? RetainedVideo[Id] : 0);
				WriteLine(Line.ToView());
				++NumRows;
			}
			bWriteFailed |= !OutputFile->Flush();
			OutputFile.Reset();
			if (bWriteFailed)
			{
				bOutIsError = true;
				Result = MakeErrorJson(FString::Printf(TEXT("Cannot write %s."), *OutputPath));
				return;
			}

			Result = FJsonDomBuilder::FObject()
				.Set(TEXT("output_path"), OutputPath)
				.Set(TEXT("rows"), int64(NumRows))
				.Set(TEXT("has_references"), bHasReferences)
				.Set(TEXT("liveness_supported"), bLivenessSupported)
				.Set(TEXT("owner_prefix"), OwnerPrefix)
				.ToString<TCondensedJsonPrintPolicy>();
		});

	if (!bHasSnapshot)
	{
		bOutIsError = true;
		return MakeErrorJson(TEXT("This trace contains no UObject snapshot."));
	}
	return Result;
}

} // namespace McpTools
