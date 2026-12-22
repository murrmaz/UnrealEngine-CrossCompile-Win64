// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include <dna3tools/Defs.h>

#include <arrayview/ArrayView.h>

#include <pma/MemoryResource.h>
#include <pma/ScopedPtr.h>

#include <n2io/Macros.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <cstddef>
#include <cstdint>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

// Every entry a compare, a conversion or a pass recorded, in encounter
// order: entry i is `code(i)`, `type(i)` and `where(i)`, i below length() (an
// assert guard). A compare that adds no entry found the readers equal across the
// whole getter surface; one that adds no Content entry found no loss.
class Report {
public:
    // The class of what an entry records: how a field diverged between two
    // readers (a compare's types) or what a converter or a pass did with a
    // datum. The fact itself is the entry's Code.
    //   Content  - genuine payload difference (data lost or wrong); the only type
    //              that fails a compare.
    //   Order    - same multiset, different order (list canonicalized); not a loss.
    //   Repr     - same meaning, different raw encoding; not a loss.
    //   Coverage - getter known not to round-trip through DNA3 yet; surfaced, but
    //              not a loss verdict. A converter records it for units the
    //              caller did not load or what will not be written back,
    //              nothing dropped from what it holds.
    //   Repair   - the converter repaired a malformed source. A compare emits
    //              it for a field MANDATORY in the format that was absent/empty
    //              on the source side, or a list lacking there what its own
    //              rows name, and populated on the round-trip side
    //              (values agree where both carry them), and for a band the
    //              source states with from past to and the round trip
    //              swapped; direction-aware - the inverse (populated ->
    //              absent/diverged, a band reversed) stays Content. An
    //              import records it at the seam where a legacy construct that
    //              is invalid as stated is re-expressed
    //              as a valid one, naming the construct and the repair; what
    //              the repair drops is in the entry, not a Loss.
    //   Loss     - information the target cannot hold, or this build cannot
    //              read to carry over (UnitUndeclared), recorded by the
    //              converter at the seam that drops it; a compare never emits it
    //              (the dropped data is absent from the target, so no reader
    //              over the target can see it). Not a compare verdict.
    //   Contradiction - two statements of one source that do not hold
    //              together in DNA3, recorded by the import that
    //              keeps both as stated and changes nothing: one entry per
    //              form of contradiction. The data error stays in the fragment
    //              the import leaves; an entry ends with the finding
    //              dna3algo::validate reports of it, and one that names none
    //              has no reference of the image for validation to judge. A
    //              compare never emits it.
    //   Rewrite  - a datum a rewrite pass re-expressed in another form, one
    //              entry per candidate it judged: what was rewritten into what
    //              with the values it derived, or why the candidate was left as
    //              it was. Recorded by the pass; a compare never emits it. A
    //              conversion records it too where it re-expresses where or how
    //              a datum is stored, nothing dropped.
    //   Invalid  - an Error dna3algo::validate reports of the fragment, recorded
    //              by the validation gate: the entries an export refuses with,
    //              alone, and those an import tool prints of the fragment it
    //              wrote. A compare never emits it.
    enum class Type : std::uint8_t {
        Content,
        Order,
        Repr,
        // The same rotation within the re-encoding tolerance, not byte-exact: a
        // Quaternion-flagged joint's rotation values are re-encoded on import.
        Reencoded,
        Coverage,
        Repair,
        Loss,
        Contradiction,
        Rewrite,
        Invalid
    };

    // What an entry states, one enumerator per fact; the entry's type follows
    // from its code (typeOf). The enumerator's NAME is what a host relies on:
    // a fact keeps its name, and no number is promised.
    enum class Code : std::uint16_t {
        // A scalar getter (number, enum, bool, index) returns another value;
        // the detail gives expected and got where it prints them.
        ScalarMismatch,
        // A string getter returns another text.
        StringMismatch,
        // A fixed-size tuple (pair, triple, color, rotation, a name with its
        // value) differs in some element.
        TupleMismatch,
        // An array getter differs in length or in some element, its component
        // arrays included.
        ArrayMismatch,
        // An index list names another set of indices.
        IndexSetMismatch,
        // A per-LOD length array differs beyond trailing zero padding.
        LODPrefixTableMismatch,
        // A mapping (key/value map, mapping pairs) differs in its pairs or in
        // their number.
        MappingMismatch,
        // The same mapping pairs stand in an order the evaluator reads
        // otherwise.
        MappingPairsReadOtherwise,
        // A pooled record of the expected reader has no match in the round-
        // trip reader.
        RecordOnlyInExpected,
        // A pooled record of the round-trip reader has no match in the
        // expected reader.
        RecordOnlyInGot,
        // A sparse list repeats one index under two values.
        IndexRepeatedUnderTwoValues,
        // A joint list of the round-trip side lacks a joint its rows name.
        JointListLacksNamedJoint,
        // An ML joints type key absent in the source is added with a value
        // other than the absent key's reading.
        MLJointsTypeKeyAddedOtherThanAbsentReading,
        // An ML joints convention incomplete in the source is completed with
        // values other than the rig's own.
        MLJointsConventionCompletedOtherThanRigOwn,
        // The same set of indices, records or pairs stands in another order.
        ListReordered,
        // The same GUI-to-raw entries, each component's in order and in the
        // same spans, the components interleaved differently.
        GUIToRawComponentsInterleavedDifferently,
        // The same function record stands under another index.
        FunctionRecordReindexed,
        // A scalar that is no rig data differs: a widened column count, a raw
        // pool size, a later file format version.
        NonRigScalarMismatch,
        // A per-LOD length array differs by trailing zero padding alone.
        LODPrefixTableZeroPaddingDiffers,
        // MLP row counts are spelled differently and give the same effective
        // rows per layer and LOD.
        MLPRowCountsSpelledDifferently,
        // Re-encoded rotations (neutral, delta rows, sparse outputs) name the
        // same rotations within tolerance.
        RotationsEqualWithinTolerance,
        // The per-LOD blend shape channel listing names another index set
        // after the round trip.
        BlendShapeChannelLODListingNotRoundTripped,
        // A mandatory list or key set absent in the source is populated on the
        // round-trip side.
        MandatoryFieldAbsentInSource,
        // A joint list lacking in the source a joint its rows name is complete
        // on the round-trip side.
        JointListIncompleteInSource,
        // An ML joints convention incomplete in the source, which the
        // evaluator ignores, is completed as the rig's own.
        MLJointsConventionIncompleteInSource,
        // Neutral translations or rotations number other than the named
        // joints; the missing are zero, the excess dropped.
        JointNeutralsSizedApartFromNames,
        // The LOD listing reaches channels past the name table; they are kept
        // unnamed.
        BlendShapeChannelsListedPastNameTable,
        // LOD prefix table rows compute a channel at LODs past its listing;
        // the channel is driven where it is listed.
        BlendShapeChannelRowsPastListing,
        // A channel is active at LODs its LOD prefix table rows stop short of;
        // it is driven at every LOD it is active at.
        BlendShapeChannelRowsShortOfListing,
        // LOD prefix table rows drive one channel from several controls; the
        // last row's control is kept as its driver.
        BlendShapeChannelDrivenFromSeveralControls,
        // A LOD prefix table listing no row, its section holding none, is
        // sized other than the LOD count; it is read as absent.
        LODPrefixTableWithoutRowsSizedApartFromLODs,
        // DNA skin weights carrying more influences on a vertex than the
        // maximum per vertex its mesh declares; the maximum is raised to the
        // widest vertex's, every influence kept. The entry names each mesh
        // with the stated and the stored maximum.
        MeshSkinInfluencesPastMaximum,
        // Raw controls are stored in the unit of the GUI control driving them,
        // not where their consumers place them.
        RawControlsFinerThanDrivingGUIControl,
        // PSD controls are read past the last LOD RDF lists their nets at;
        // each is stored in its coarsest consumer's unit.
        PSDControlsReadPastNetListing,
        // An RBF control several solvers write, that nothing reads and the
        // fragment does not carry, is emptied and not authored.
        RBFControlWrittenBySeveralSolversUnread,
        // The ML joints module omits type keys; the pairings are kept under
        // the evaluator's reading of an absent key.
        MLJointsTypeKeysAbsent,
        // The ML joints module omits convention keys; it is read in the rig's
        // own convention.
        MLJointsConventionKeysAbsent,
        // ML scatter rows compute a joint listed at no LOD; the rows are kept,
        // the joint resident where its descendants are.
        MLScatterJointListedAtNoLOD,
        // An ML operation is listed at other LODs than the operations reading
        // it; stored where it is read, its listing kept.
        MLOperationListedApartFromReaders,
        // An ML operation is listed at LODs where nothing reads it or uses its
        // outputs; its listing loses those LODs.
        MLOperationListedWhereUnused,
        // An ML gather is listed short of the MLP operation reading it; its
        // listing gains the MLP's LODs.
        MLGatherListedShortOfNetwork,
        // An ML scatter is listed at other LODs than the MLP operation it
        // reads; its rows follow the scatter's listing.
        MLScatterListedApartFromNetwork,
        // GUI-to-raw or animated map entries state a band with from past to;
        // stored, or written back, with from and to swapped, which both
        // evaluators read alike.
        BandsStatedReversed,
        // Quaternion-flagged joints' neutral rotations and Euler delta rows
        // are stored as quaternions; an export gives back their rotations,
        // not their numbers.
        QuaternionFlaggedJointRotationsReencoded,
        // Joints moved to the chunk of a driver active at that LOD; the entry
        // names every one with its two LODs.
        JointsRehomedToDriverLOD,
        // Animated maps a merge's import paired and lists at a LOD a mapping
        // row reads them at, moved to the chunk of that LOD; the entry names
        // every one with its two LODs.
        AnimatedMapsRehomedToMappingLOD,
        // RAF vertex tables shorter than their mesh's count, taken with the
        // masks at the count; the entry names each mesh it records with the
        // two lengths.
        RAFVertexTableShortOfMesh,
        // Meshes the fragment holds outside the recorded index list of the
        // export's format; not exported. The entry names each.
        MeshesOutsideRecordedIndexList,
        // A delta block names no delta group; not exported.
        DeltaBlockNamesNoGroup,
        // Two delta blocks of one LOD name one group; the first is exported.
        DeltaGroupNamedByTwoBlocks,
        // A delta group's columns exceed what a DNA joint group holds; the
        // group is exported without inputs or rows.
        DeltaGroupColumnsExceedJointGroup,
        // A delta block column names no control or repeats an earlier column;
        // not exported.
        DeltaBlockColumnNullOrRepeated,
        // A delta block's deltas number other than rows x columns; normalized
        // to that size.
        DeltaMatrixNotRowsByColumns,
        // No Euler spelling of a quaternion delta re-encodes on the record's
        // hemisphere; the decode is exported.
        DeltaEulerOffRecordHemisphere,
        // A mesh pool's component or index lists carry different lengths;
        // zipped, the entries past the zip dropped. Or a DNA mesh's skin or
        // blend-shape targets disagree with the vertex count the import gives
        // it, or that count stands on its targets alone, a lower bound: the
        // skin fitted to the count (vertices past it dropped, missing ones
        // given no influence), deltas at a vertex past it dropped.
        MeshComponentListsSizedApart,
        // A blend-shape target's vertex indices are out of order; sorted with
        // their deltas, the stated order dropped.
        BlendShapeTargetVerticesOutOfOrder,
        // Mesh blend shape channel mappings name a mesh or channel the rig
        // does not hold; stored naming none, left out of the export.
        MeshBlendShapeChannelMappingsNameNoObject,
        // A mesh carries more UV sets than the one UV channel a DNA holds; the
        // others are dropped.
        MeshUVSetsBeyondOne,
        // Several geometry or skin rows name one mesh, of which a DNA holds
        // one; each is written over the ones before it.
        MeshNamedBySeveralRows,
        // Face, skin or blend-shape target spans reach past their pools; each
        // one's prefix inside the pool is exported.
        LookupSpansPastPool,
        // LOD prefix table rows state a channel's driver once more; the
        // repeats are dropped.
        BlendShapeChannelDriverRepeated,
        // RDF's blend shape channel listing indexes the companion DNA's
        // channel table, which the import does not author; dropped.
        BlendShapeChannelListingIndexesCompanionDNA,
        // RDF lists the blend shape channels otherwise than the already-
        // imported rig; RDF's listing is dropped, the rig's stays.
        BlendShapeChannelListingOtherThanRig,
        // Driven channels no LOD lists; their drivers are dropped.
        BlendShapeChannelsDrivenListedAtNoLOD,
        // Channels driven from a control the DNA does not hold; their drivers
        // are dropped.
        BlendShapeChannelsDrivenFromControlNotInDNA,
        // RDF animated map records name a texture map or mask RDF does not
        // hold; dropped.
        AnimatedMapRecordsNameNoTextureMapOrMask,
        // RDF animated map records name no texture mask and so activate no
        // channel; dropped.
        AnimatedMapRecordsNameNoMask,
        // RDF animated map records no expression activates; dropped.
        AnimatedMapRecordsUnactivated,
        // Activations repeat a (driving control, texture map, mask) triple
        // already stated; dropped.
        AnimatedMapActivationsRepeated,
        // Records of one phase repeat a texture map; the export writes one
        // record per (phase, texture map).
        AnimatedMapRecordsRepeatTextureMap,
        // A phase's animated maps activate with no driving control; dropped.
        AnimatedMapActivationsWithoutDrivingControl,
        // RDF lists a channel subset by the companion DNA's channel table;
        // dropped, the channels listed at none of those LODs.
        AnimatedMapChannelListingIndexesCompanionDNA,
        // The LOD listing names a channel subset by the fragment's own channel
        // order; RDF reads it against the companion DNA's table.
        AnimatedMapChannelListingByOwnOrder,
        // Channels the companion DNA's channel table does not hold are listed
        // at no LOD.
        AnimatedMapChannelsNotInCompanionDNA,
        // Mappings drive channels without a texture binding; dropped.
        AnimatedMapMappingsWithoutTextureBinding,
        // Mappings whose control drives no exported phase; dropped.
        AnimatedMapMappingsControlDrivesNoPhase,
        // Further mappings of one (control, channel) pair - its band's other
        // intervals - are dropped.
        AnimatedMapBandFurtherIntervals,
        // Mappings carry a band other than the identity band; the band is
        // dropped.
        AnimatedMapBandNotIdentity,
        // Mappings driven from a control the DNA does not hold; dropped.
        AnimatedMapMappingsControlNotInDNA,
        // Mappings drive a map the DNA does not hold; dropped.
        AnimatedMapMappingsMapNotInDNA,
        // GUI-to-raw entries are stored per LOD unit, which keeps no order
        // across units; an export lists them unit by unit.
        GUIToRawOrderAcrossUnits,
        // A DNA PSD row names no PSD control of the rig; its triplets are
        // dropped.
        PSDRowNamesNoPSDControl,
        // A DNA PSD row's inputs name a column no control answers to; stored
        // null, absent from the DNA export.
        PSDRowInputsNameNoControl,
        // A PSD net's output expression names no phase; no control computes
        // the net and it is dropped.
        PSDNetOutputNamesNoPhase,
        // A PSD net's output phase is driven by a non-PSD control; the net's
        // PSD control displaces it.
        PSDNetOutputPhaseDrivenByOtherControl,
        // A PSD net's inputs name a phase with no driving control; stored
        // null, exported as expression 0.
        PSDNetInputsNameUndrivenPhase,
        // A PSD net names another PSD definition than its output derives; the
        // export writes the derived one.
        PSDNetDefinitionOtherThanDerived,
        // A PSD net's output derives no PSD definition RDF holds; the export
        // writes definition 0.
        PSDNetDefinitionUnderived,
        // The fragment holds no PSD definition and RDF reads one per net; the
        // nets are written with definition 0.
        PSDDefinitionsAbsent,
        // A slot of RDF's PSD control order names no control of the fragment;
        // it is stated with no net, a file RDF's validation refuses.
        PSDControlSlotNamesNoControl,
        // A PSD control RDF's list holds whose net the export leaves out; it is
        // stated with no net, a file RDF's validation refuses.
        PSDControlNetLeftOut,
        // An RBF pose input is no raw control the export lists; dropped.
        RBFPoseInputNotRawControl,
        // An RBF pose output's control drives no exported expression; dropped.
        RBFPoseOutputDrivesNoExpression,
        // RBF solvers state a normalize method; RDF holds none, so it is
        // dropped.
        RBFSolverNormalizeMethodUnheld,
        // RBF solvers state an automatic radius mode; RDF holds none, so it
        // is dropped.
        RBFSolverAutomaticRadiusModeUnheld,
        // RBF solvers state a twist axis; RDF holds none, so it is dropped.
        RBFSolverAxisUnheld,
        // RBF solvers state a radius other than 0; RDF holds none, so it is
        // dropped.
        RBFSolverRadiusUnheld,
        // RBF solvers state a weight threshold other than 0; RDF holds none,
        // so it is dropped.
        RBFSolverWeightThresholdUnheld,
        // RBF solvers state driver values (any deltas, zeros too); RDF holds
        // none, so they are dropped.
        RBFSolverDriverValuesUnheld,
        // ML joints pairings name a joint past the rig's joints; dropped.
        MLJointsPairingsPastJoints,
        // DNA skin influences whose joint index is missing or past the rig's
        // joints; the index dropped, the weight kept with no joint.
        MeshSkinInfluencesPastJoints,
        // DNA blend shape targets whose channel index is past the rig's
        // channels; the index dropped, the target kept with no channel.
        MeshBlendShapeTargetsPastChannels,
        // RDF split-map masks whose mesh index is past the RDF's meshes; the
        // index dropped, the mask kept with no mesh.
        SplitMapMasksPastMeshes,
        // ML joints pairings name an input no scatter writes; dropped.
        MLJointsPairingsNameUnwrittenInput,
        // Several ML networks write one component group of a joint
        // (translation, rotation or scale) at a LOD they share: per LOD, the
        // network of the group's first pairing computed there (a rotation's:
        // of its first pairing) keeps the group there and the others'
        // pairings of it are dropped there, as is a later pairing of an
        // attribute it writes. The legacy evaluator reads a joint's first
        // rotation writer alone and adds translation and scale writers; the
        // imported rig evaluates the first alone. The import's entry names
        // each joint and group with the network kept and each network
        // dropped with its pairings and the LODs.
        MLJointsGroupWrittenBySeveralNetworks,
        // Fused ML controls are not in scatter and output order; the export
        // gives the slots back in that order, so outputs swap controls.
        MLControlsOutOfScatterOrder,
        // An ML scatter's stated rows per LOD differ from those the placement
        // derives; the stated rows are dropped.
        MLScatterRowsPerLODStatedOtherwise,
        // An ML scatter names several MLP operations in the sets ahead of its
        // own; its rows read the first, what the others write is dropped.
        MLScatterNamesSeveralNetworks,
        // An ML scatter writes outputs past what its network produces; their
        // rows are dropped.
        MLScatterOutputsPastNetworkWidth,
        // An ML scatter names one MLP operation in several dependency entries,
        // its prefix ending inside the copies; the last copy is read.
        MLScatterNetworkNamedRepeatedly,
        // Two ML scatters consume the same operations; the export writes their
        // outputs as one scatter over the concatenated positions. One entry
        // per scatter continuing such a span.
        MLScattersConsumeSameOperations,
        // A weighted sum states other outputs than its first dependency
        // produces; the export writes the dependency's width.
        MLWeightedSumOutputsOtherThanWidth,
        // No dependency of a weighted sum gives a width; its output length
        // exports as 0.
        MLWeightedSumWithoutWidth,
        // Neural networks named by no MLP operation; dropped.
        NeuralNetworksNamedByNoOperation,
        // Fused ML controls are named with the empty string; a slot records no
        // empty name, so a DNA export derives one.
        MLControlsNamedEmpty,
        // A network operation continuing no network has no recorded listing;
        // the export lists its network where it is stored.
        MLNetworkListingUnrecorded,
        // ML graphs without operations after the last graph with any; dropped.
        MLGraphsWithoutOperations,
        // TransformScatter outputs have no recorded DNA control; the export
        // assigns them ML controls after the recorded ones.
        MLScatterOutputsWithoutRecordedControl,
        // Recorded ML control slots have no TransformScatter output left; they
        // export unwritten.
        MLControlSlotsWithoutScatterOutput,
        // Gather inputs name no control the DNA holds; left out, each with
        // what every operation reading the gather's rows holds for it: a
        // network's first-layer weight column, a weighted sum's row, and a
        // scatter's output, which an entry of the scatter operation counts.
        MLGatherInputsNameNoDNAControl,
        // TransformScatter operations name a measure no row of theirs is a
        // number of, other than the descriptor's; legacy DNA has no key for
        // it, so it is dropped and an import of the export writes the file's
        // unit. An operation naming none there states nothing to drop. The
        // entry names the first such operation and one measure it drops,
        // the translation measure where it drops both.
        MLScatterUnreadMeasureOtherThanDescriptor,
        // ML joint outputs referenced outside the ML layer keep their
        // MLControl through a ControlScatter twin.
        MLJointOutputsTwinnedAsControlScatter,
        // The DNA export refuses the ML layer as imported; every fused ML
        // control keeps the name the DNA states. The refusing export prints
        // its own line on stderr.
        MLLayerRefusedByDNAExport,
        // A twist's or swing's blend weights are not parallel to its outputs;
        // dropped.
        TwistSwingBlendWeightsNotParallel,
        // A twist's or swing's input controls are not the list the export
        // rebuilds from the joints they drive; the stated list is dropped.
        TwistSwingInputControlsStatedOtherwise,
        // A twist's or swing's stored form is not the one the target format's
        // consumer applies; dropped.
        TwistSwingFormNotConsumerForm,
        // A twist's or swing's axis and blend weights other than the default;
        // RDF holds neither, so they are dropped.
        TwistSwingAxisAndBlendWeightsNotDefault,
        // Unit types and columns of the fragment the export writes nothing
        // of; dropped. One entry per export, naming each with its
        // numRecords; a column the target format's import restores counts
        // only the records that differ from what it restores.
        UnitsUnheld,
        // The DNA file version a DNA source recorded is below the one the
        // layers the DNA export writes enter at; the file states that one.
        DNAFileVersionRaised,
        // A Left or Right joint mirrors itself or states no mirror; stated
        // NoSymmetry.
        JointSideWithoutMirror,
        // A joint's mirror is no joint of RDF's joint order or does not
        // mirror it back; the joint is stated its own mirror, a Left or Right
        // side of it NoSymmetry.
        JointMirrorNotReciprocal,
        // Vertices of a symmetry mesh stating a side per pairing pair with a
        // vertex not pairing them back, or past its pairings; each is stated
        // its own pair, a Left or Right side of it NoSymmetry. One entry per
        // symmetry mesh.
        VertexMirrorNotReciprocal,
        // An expression declares another number of phases than it holds -
        // those its records spell or an operand reads; the held ones are
        // stored.
        ExpressionPhaseLengthDeclaredOtherwise,
        // A phase's function reads an operand at a phase the operand does not
        // hold; the input is stored null.
        ExpressionPhaseOperandUnheld,
        // An expression's phase records number a phase off its rank; the
        // phases are stored by rank.
        ExpressionPhaseNumbersNotRanks,
        // An expression's own record states what its phase records carry
        // (driver, animated maps, mesh deformations, regions); dropped.
        ExpressionOwnRecordStatesWhatPhasesCarry,
        // An expression's stated type or function type is not the one the
        // export derives; the stated one is dropped.
        ExpressionStatedTypeNotDerived,
        // A phase lists a region more than once; the repeat is dropped.
        ExpressionRegionListedMoreThanOnce,
        // A record's meshes and deformation types differ in length; a mesh
        // past the types has none, a type past the meshes is dropped.
        ExpressionMeshDeformationListsSizedApart,
        // A record lists a mesh more than once; the phase deforms it once, by
        // the types its listings state together.
        ExpressionMeshListedMoreThanOnce,
        // A record's mesh deformations are not in RDF's mesh order; the export
        // lists them in that order.
        ExpressionMeshDeformationsOutOfMeshOrder,
        // A phase lists other mesh deformations than the expression's phases
        // list together; RDF writes the shared list.
        ExpressionPhaseMeshDeformationsNotShared,
        // A phase's function is not the one RDF derives from phase 0's, which
        // alone RDF holds; dropped.
        ExpressionPhaseFunctionNotDerived,
        // A phase's exported name is not its record's name; the record's is
        // written.
        ExpressionPhaseNameNotRecordName,
        // Parts listing a phase are no region RDF holds; dropped.
        ExpressionPhasePartsNotRDFRegions,
        // A phase exported to rig names a driving control the fragment does
        // not hold; its record is stated exported with no control, a file
        // RDF's validation refuses.
        ExportedPhaseDriverNamesNoControl,
        // A phase reference resolves to no exported phase; written as
        // expression 0.
        PhaseReferenceUnresolved,
        // An input holds no phase reference; written as expression 0.
        PhaseReferenceAbsent,
        // A referenced control drives no exported phase; written as expression
        // 0.
        ControlDrivesNoExportedPhase,
        // A referenced control drives several phases; exported as the first.
        ControlDrivesSeveralPhases,
        // An expression driven by the pose controls of a re-expressed solver
        // alone is removed with its phases.
        ExpressionDrivenByRewrittenSolverAlone,
        // An expression phase no expression lists, driven by such a pose
        // control alone, is removed.
        ExpressionPhaseDrivenByRewrittenSolverAlone,
        // A part member entry or member role names no part of the fragment;
        // dropped.
        PartMemberNamesNoPart,
        // A part is neither an RDF region nor an RDF joint group on record;
        // dropped.
        PartNeitherRegionNorJointGroup,
        // A region or joint group part has a parent, mirror, side, vocabulary,
        // member roles or other object types; dropped.
        PartBeyondFlatJointList,
        // A split joint lacks its cells or is listed by no or by several joint
        // groups RDF holds; dropped.
        SplitJointNotExpressible,
        // A split map mask names a mesh the RDF or RAF export does not
        // write; the mask is dropped.
        SplitMapMaskNamesNoExportedMesh,
        // A split map carries more masks than the one RDF holds; the others
        // are dropped.
        SplitMapMasksBeyondOne,
        // Split map masks name no split map; dropped.
        SplitMapMasksNameNoSplitMap,
        // A mix region set beyond the one region-affiliation set RDF holds;
        // dropped with its regions.
        MixRegionSetsBeyondOne,
        // A mix region names no region-affiliation set; dropped.
        MixRegionNamesNoSet,
        // The fragment holds no shader and RDF reads one per mesh; the meshes
        // are shaded by a declared one of Unspecified type.
        ShadersAbsent,
        // A shader input samples a UV set id naming no UV set; the reference
        // is dropped.
        ShaderInputNamesNoUVSet,
        // A shader input samples a UV set; RDF has no UV-set notion, so the
        // set is dropped.
        ShaderInputUVSetUnheld,
        // A format names an RBF solver or pose otherwise than the already-
        // imported rig; the rig's name stays.
        RBFSolverOrPoseNamedOtherThanRig,
        // Dotted DNA map names split into a held texture map and mask no way
        // or several ways; the maps stay without a texture binding.
        AnimatedMapNamesSplitNotUniquely,
        // DNA's row order, RDF's activation order and the rows' units
        // conflict; the rows are stored in RDF's activation order.
        AnimatedMapRowOrderConflict,
        // A RAF affiliates joints or meshes the rig does not carry; dropped.
        RAFAffiliationsPastRig,
        // A record's members resolve to no object the rig carries; dropped,
        // with what runs parallel to them.
        MembersResolveToNoRigObject,
        // A record's references name no object the export holds; dropped.
        ReferencesNameNoExportedObject,
        // A single reference names no object or type RDF holds; written as
        // index 0.
        ReferenceNamesNoRDFObject,
        // Records past RDF's count range; dropped from the table or from the
        // LOD lists.
        RecordsBeyondRDFRange,
        // A record's reference list runs past RDF's count range; the
        // references past it are dropped.
        ReferencesBeyondRDFRange,
        // An object is active at a LOD past the LODs exported; that activation
        // is dropped.
        ActivationBeyondExportedLODs,
        // A per-LOD list repeats an index within one LOD; the repeats are
        // dropped.
        LODListIndexRepeated,
        // A per-LOD list names indices past the objects; dropped.
        LODListIndexPastObjects,
        // Not every unit a LOD evaluates is loaded; the list of each such LOD
        // holds the loaded units' objects.
        LODUnitsNotAllLoaded,
        // Columns or lists that run in parallel differ in length; the common
        // prefix is kept.
        ParallelColumnsSizedApart,
        // Units of one type and unit version, in a fragment above the latest
        // file version, that this build does not declare: left unread,
        // nothing of them written.
        UnitUndeclared,
        // LOD prefix table rows name animated maps at LODs past their listing;
        // both kept as stated.
        AnimatedMapRowsPastListing,
        // Mesh blend shape channel mappings or blend-shape targets name
        // channels at LODs past their listing; both kept as stated.
        MeshBlendShapeChannelsPastListing,
        // Joint group rows name joints at LODs past their listing; both kept
        // as stated.
        JointGroupRowsPastListing,
        // A PSD net is listed short of a mesh its output expression deforms by
        // joints; both kept as stated.
        PSDNetListingShortOfDeformedMesh,
        // RDF split-map masks whose weights are not one per vertex of their
        // mesh; kept as stated.
        SplitMapMaskSizedApartFromMesh,
        // DNA vertex layouts naming a position index at or past their mesh's
        // vertex count; kept as stated.
        MeshVertexLayoutPositionsPastNumVertices,
        // RBF controls several solvers write that are read, or unread and
        // already carried by the fragment, are kept as the DNA states them;
        // the entry names every one with its solvers.
        RBFControlWrittenBySeveralSolvers,
        // A half-rotation RBF solver is re-expressed as a twist; the entry
        // gives the values derived.
        RBFSolverReexpressedAsTwist,
        // A candidate RBF solver is left as it was; the entry gives the
        // reason.
        RBFSolverLeftAsItWas,
        // A pose of a re-expressed solver is referenced beyond those solvers;
        // kept with its rows.
        RBFPoseReferencedBeyondItsSolvers,
        // A pose whose every listing solver was re-expressed is removed with
        // its pose controls and delta rows.
        RBFPoseRemovedWithItsSolvers,
        // The fragment could not be restored after a refused step of the pass;
        // it is unusable and must be discarded.
        FragmentNotRestored,
        // An ML scatter names an MLP operation in its own set or later, which
        // the evaluator has not run when it writes the scatter. One entry a
        // scatter. Beside a producer, the entries naming one are left out of
        // the stored dependencies: the entry counts them and names the
        // first. Without a producer, no network writes the scatter, its rows
        // take positions from 0.
        MLScatterNamesLaterNetworks,
        // An RDF raw control a merge pairs with no stored raw control is read
        // by RBF poses the import authors; those inputs are stored as the
        // null id. One entry per such control: its name and the number of
        // poses reading it.
        RBFPoseInputsNameUnpairedRawControl,
        // Terms of a weighted sum name no operation of its graph (a null, a
        // control, an op of another graph); the legacy export leaves each out,
        // with the weight the sum holds for it where it holds one. One entry
        // per sum: the number of terms left out.
        MLWeightedSumTermsLeftOut,
        // The same for the dependencies of an ML operation of another type
        // (Gather, Network, ControlScatter, TransformScatter): the legacy
        // export leaves each out of the operation's dependency lists. One
        // entry per operation: the number left out.
        MLOperationDependenciesLeftOut,
        // A legacy RBF pose's outputs name controls the rig carries that are
        // no RBF control, the one kind a pose writes; dropped, with their
        // weights where the format holds them. One entry per pose.
        RBFPoseOutputsNameNoRBFControl,
        // An RBF solver holds no deltas, a definition alone no evaluator
        // evaluates; a legacy solver is always evaluated, so the DNA export
        // leaves the solver out and keeps its poses. One entry per solver.
        RBFSolverWithoutDeltasLeftOut,
        // A legacy ML scatter's outputs name controls the rig carries that
        // are no ML control, the one kind a scatter writes; dropped. One
        // entry per scatter.
        MLScatterOutputsNameNoMLControl,
        // An Error dna3algo::validate reports of the fragment; the entry
        // opens with the finding's IssueCode name.
        ValidationError
    };

    // `memRes` holds the entries (nullptr = default resource).
    DNA3TOOLS_API explicit Report(pma::MemoryResource* memRes = nullptr);
    DNA3TOOLS_API ~Report();
    Report(const Report&) = delete;
    Report& operator=(const Report&) = delete;

    // Copies `where`, a compare's "<getter(arguments)>: <detail>" location or
    // a converter's note, onto the report's resource. `code` is an enumerator
    // (asserted).
    DNA3TOOLS_API void add(Code code, av::ConstArrayView<char> where);
    DNA3TOOLS_API std::size_t length() const;
    DNA3TOOLS_API bool empty() const;
    DNA3TOOLS_API Code code(std::size_t index) const;
    // typeOf(code(index)).
    DNA3TOOLS_API Type type(std::size_t index) const;
    // Views the report's own storage, a NUL behind the last character; valid
    // until the report is destroyed, across later adds.
    DNA3TOOLS_API av::ConstArrayView<char> where(std::size_t index) const;
    DNA3TOOLS_API std::size_t numEntries(Type type) const;
    DNA3TOOLS_API std::size_t numEntries(Code code) const;
    // The first Content entry's text, else the first entry's of any type,
    // else an empty view; it lives as where()'s does.
    DNA3TOOLS_API av::ConstArrayView<char> summary() const;

private:
    friend struct ReportAccess;

    struct Impl;
    pma::ScopedPtr<Impl, pma::PolyAllocatorDestroy<Impl>> pImpl;
};

// The type of every entry stating `code`; Content for a value no enumerator
// holds.
DNA3TOOLS_API Report::Type typeOf(Report::Code code);

// The enumerator's spelling; "?" for a value no enumerator holds.
DNA3TOOLS_API const char* codeName(Report::Code code);

inline const char* toString(Report::Type type) {
    switch (type) {
    case Report::Type::Content:
        return "CONTENT";
    case Report::Type::Order:
        return "ORDER-ONLY";
    case Report::Type::Repr:
        return "REPRESENTATION-ONLY";
    case Report::Type::Reencoded:
        return "RE-ENCODED";
    case Report::Type::Coverage:
        return "COVERAGE-GAP";
    case Report::Type::Repair:
        return "REPAIR";
    case Report::Type::Loss:
        return "LOSS";
    case Report::Type::Contradiction:
        return "CONTRADICTION";
    case Report::Type::Rewrite:
        return "REWRITE";
    case Report::Type::Invalid:
        return "INVALID";
    }
    return "?";
}

}  // namespace dna3tools
