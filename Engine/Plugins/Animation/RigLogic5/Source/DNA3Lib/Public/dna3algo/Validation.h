// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

// Semantic validation: data-level invariants the structural gates
// (dna3::Fragment::validate tiers) don't cover. One entry point per level
// (a single Fragment, or a whole DNA validated as one aggregate) runs the
// configured checks through read-only handles; findings stream to a caller-owned
// sink, so the policy (abort on first, collect all, filter by severity) is
// the sink's return value, not a parameter.

#include "dna3algo/Defs.h"
#include "dna3algo/Objects.h"
#include "dna3algo/Selection.h"
#include "dna3algo/Types.h"

#include <dna3/DNA.h>

#include <n2io/Image.h>
#include <n2io/PersistentId.h>
#include <n2io/TypeDefs.h>

#include <cstdint>

namespace dna3algo {

// The ceilings of NumRBFSolverPoses and NumConstraintPathSteps: past them
// a compile from source holds more than the format's size bounds - a
// solver's P poses compile P x P coefficients and a cubic solve, a unit's
// path steps its targets times their chains' depth.
constexpr std::uint32_t kMaxNumRBFSolverPoses = 4096u;
constexpr std::uint32_t kMaxNumConstraintPathSteps = 16777216u;
// The ceiling of NumPSDStepsByPosition: past it the walks over a fragment's
// roles by position cost time without bound in what is stored.
constexpr std::uint32_t kMaxNumPSDStepsByPosition = 65536u;
// The ceiling of NumMLChunkClosureReads: past it the searches of
// EvaluationDependencyCycle's graph for a chunk's own writes cost time, and
// the relays it keeps for one chunk alone bytes, without bound in what is
// stored: a closure's cells times the chunks reading it, as no walk linear
// in the closures answers every chunk whether its closures reach a control
// it writes. Every suite rig counts 0; at the ceiling, read over Gather
// inputs, the graph draws 17 MB, and at most about 52 MB where every cell
// is a list entry naming a set of its own (about 200 bytes a cell).
constexpr std::uint32_t kMaxNumMLChunkClosureReads = 262144u;

// The smallest magnitude a 16-bit float rounds to infinity under
// round-to-nearest-even: the midpoint of the largest finite half, 65504,
// and 65536.
constexpr float kHalfFloatInfinityFrom = 65520.0f;

// A code's number never moves: a code is appended, ahead of Count. A
// removed code's number is a hole, never given again: 46, 51 and 72. No
// table holds a hole, and the code past it states its number.
enum class IssueCode : std::uint16_t {
    // A stored PersistentId (a null id means "no reference" and always
    // passes) resolves to no object of the referrer's asset. `field` names
    // the column, `reference` carries the dangling id. An AllowUnresolved
    // column is outside this check: its ids may name objects that are
    // not loaded. Checked only off a whole asset: a fragment may hold an
    // entry whose id another fragment of the asset assigned, so on a part
    // an id resolves in the set or is assumed to resolve outside it,
    // whatever fragment its stamp names.
    DanglingReference = 0,
    // A stored reference's kind differs from the column's declared Target
    // domain - a wrong-kind id can still RESOLVE (kinds share the ordinal
    // space), so this is validated before membership, and on an
    // AllowUnresolved column that declares a Target it is checked before
    // the asset. `reference` carries the offending id.
    ReferenceTargetMismatch,
    // A stored reference's database or asset stamp differs from the
    // referrer fragment's: the only authored relationship between assets
    // is a composition, so the compositions unit's columns are the only
    // ones outside this check. The stamp alone decides,
    // resolved or not, on an AllowUnresolved column too, under either
    // ForeignReferences policy, and the cell is checked no further.
    // `object` = the referrer, `reference` = the id, `index` / `subIndex`
    // = the cell's position, `field` the column.
    ReferenceForeignAsset,
    // A null element in a required reference list - one the runtime refuses
    // a null in: a twist's or swing's input or output joints, an RBF pose's
    // input or output controls, an ML operation's regions, a constraint's
    // target joints - or a constraint's null constrainedJointIds cell (an
    // entry that writes nothing), or the null OwnerRef cell of a keyless
    // unit's own entry: a delta block's `deltaGroupId`, a gui-to-raw
    // entry's `guiId`, an auxiliary entry's owner (a split map mask's
    // `splitMapId` among them) - or a delta block's `controlIds` column,
    // whose deltas no control drives. Not checked: an ML
    // configuration row and a part's members and member roles
    // (MLOperationConfigurationOwnerInvalid's, PartMembersUnowned's,
    // PartMemberRolesUnowned's); any other row inside a record or a keyed
    // entry, which may stand detached; a unit the base schema does not
    // declare. `object` = the entry (null for a keyless unit's), `unit` /
    // `field` the column, `index` the slot (a keyless unit's: the entry),
    // `subIndex` the position (0 for a flat cell).
    RequiredReferenceNull,
    // An entry of a declared binding (Reflect<Owner>::Bindings) with some
    // members set and others null; `object` = the entry's owner, `unit` /
    // `field` = the first null member's column, `unitId` / `index` /
    // `subIndex` = the entry's unit and position.
    BindingIncomplete,
    // A ParallelTo column its schema tags Required is empty
    // beside a populated anchor, or a Matrix so declared is empty beside
    // populated rows AND columns anchors (beside an empty columns anchor a
    // matrix holds rows x 0 cells). Checked from the schema walk of the
    // schemas the fragment is read under, over every unit, record and keyed
    // entry; a unit none of them declares is not checked. `unit` and `field`
    // name the column, `index` the record (an array element's index, a
    // keyed entry's slot, 0 for a keyless unit's direct column), `object`
    // the keyed entry's id (a keyed table's record carries its slot's),
    // `subIndex` the anchor's length. The checks that index the column by
    // its anchor abstain on the record this code reports.
    RequiredColumnAbsent,

    // The row codes - UnknownDeltaGroupAttribute, DeltaGroupDuplicateRow,
    // DeltaRowRepresentationMismatch - check a delta block's rows (`index`
    // = the block, `object` = the row's joint) and an RBF solver's rows
    // (`index` = solver, `object` = the solver, `reference` = the row's
    // joint, null for a stored null cell) alike; UnknownDeltaGroupAttribute
    // and DeltaRowRepresentationMismatch check a transform scatter op's
    // outputs too (`index` = op slot, `object` = the op, `reference` = the
    // output's joint). `subIndex` = the row.
    // DeltaGroupDuplicateBlock and DeltaGroupDuplicateColumn are a delta
    // block's alone; a scatter output written twice is
    // MLScatterOutputDuplicate's. A block's matrix shape is the UnitLayout
    // gate's (rows x columns or empty), never a finding here.
    //
    // A delta block row, RBF solver row or transform scatter output carries
    // a tag outside TranslationX .. ScaleZ.
    UnknownDeltaGroupAttribute,
    // A delta block or an RBF solver lists the same (jointId, attribute) row
    // more than once; `subIndex` = the repeated row.
    DeltaGroupDuplicateRow,
    // One unit holds two blocks of one group - a group's rows at a LOD are
    // one block; `object` = the group, `index` = the later block,
    // `subIndex` = the first (`field` = "deltaGroupId").
    DeltaGroupDuplicateBlock,
    // A delta block names one control in two columns; `object` = the group,
    // `reference` = the control, `index` = the block, `subIndex` = the
    // repeated column (`field` = "controlIds").
    DeltaGroupDuplicateColumn,
    // Within one delta group, RBF solver or transform scatter op, one joint's
    // rotation rows mix the Euler and Quaternion families - a joint's record
    // holds one rotation representation; `subIndex` = the first row of the
    // other family. A family without all its members is sparse, not a
    // finding.
    DeltaRowRepresentationMismatch,
    // One joint's rows of one component - translation, rotation (either
    // family) or scale - live in more than one delta block of the fragment,
    // whatever groups and units the blocks are of (two blocks of one group
    // in one unit are DeltaGroupDuplicateBlock's too); a component's
    // completeness within the block is not checked here. One finding per
    // (joint, component): the first such row outside the block first holding one,
    // in chunk then block order, reports; `object` = the joint, `unitId` /
    // `index` / `subIndex` = the reporting row's unit, block and row,
    // `reference` / `measure` = the first block's group and unit, `field` =
    // attributes. A block naming no group of the table holds no row. Not
    // checked: two components of one joint in two blocks, the blocks of two
    // fragments, and the other writers of a joint (a twist, a swing, an ML
    // transform scatter, an RBF solver), which compose with a block's.
    DeltaGroupComponentRowsSplit,

    // No self-parented (root) joint across every LOD chunk of every
    // validated fragment of one ASSET that has joints. An asset holds at
    // least one root, not exactly one: a part-based asset (a pair of
    // gloves, each hand its own part) carries several, and every joint must
    // reach one (JointHierarchyUnreachable). Checked only off a whole
    // asset: the root may be in a fragment outside the set. `index` = 0,
    // `assetId` / `fragmentId` = the asset's first validated fragment.
    NumJointHierarchyRoots,

    // Warning: unpaired (self-mirrored) joints must read Center or
    // NoSymmetry; paired joints must read Left or Right.
    JointSymmetrySideInvalid,
    // Warning: mirror(mirror(joint)) != joint.
    JointSymmetryNotReciprocal,

    // Warning: a mesh-symmetry entry's vertexPairings column is not one
    // entry per vertex of its mesh's numVertices (`subIndex` = that count).
    NumMeshSymmetryVertices,
    // A vertex pairing indexes outside the entry's vertex range.
    MeshSymmetryPairingRange,
    // Warning: unpaired (self-paired) vertices must read Center or
    // NoSymmetry; paired vertices must read Left or Right.
    MeshSymmetrySideInvalid,
    // Warning: pairing(pairing(vertex)) != vertex.
    MeshSymmetryNotReciprocal,

    // A SplitJoint entry's multiplier is outside [0, 1] beyond float-noise
    // tolerance. `measure` carries the value.
    SplitJointMultiplierRange,
    // A SplitMapMask weight is outside [0, 1] beyond float-noise tolerance.
    // `measure` carries the value.
    SplitMapWeightRange,
    // A stored quaternion - the neutralRotations entry of a joint whose
    // neutralRotationAttributes name the quaternion family, the rotation of
    // a SplitJoint whose rotationAttributes do, the rotation field of a
    // constraint's `offsets` or `targetOffsets` record, or a pose's target
    // of an RBF solver measuring a rotation (Quaternion, SwingAngle or
    // TwistAngle): a joint's four quaternion rows of `deltas` at the pose -
    // has a norm off 1 beyond 1e-3; `measure` carries the norm. The
    // unauthored all-zero record is included for the neutrals, split joints
    // and solver targets and EXCLUDED for the offset records, whose all-zero
    // field is the identity rotation, checked whatever the entry's
    // offsetSources cell says. A record whose tags are
    // NeutralAttributeInvalid has no family to check; a delta block's rows
    // and a solver's rows under Euclidean are deltas, never checked. For the
    // offset columns `unit` = the table and `subIndex` = the target position
    // (0 for `offsets`). A solver reports once per pose, at the first joint
    // whose target is off (a joint short of a quaternion row and the rows
    // naming no joint are not checked): `field` deltas, `object` = the
    // solver, `reference` = the pose, `index` = solver, `subIndex` = the
    // pose's position in the solver's list.
    NonUnitQuaternion,
    // A stored record's component tags - a joint's
    // neutralTranslationAttributes / neutralRotationAttributes /
    // neutralScaleAttributes entry or a SplitJoint's rotationAttributes
    // (`field` = the column) - do not name the record's family once per
    // component, an Invalid tag read as the slot's Euler-order default
    // (TranslationX .. Z, ScaleX .. Z, EulerX .. Z, the fourth rotation slot
    // unused - never a quaternion component, so a quaternion record names
    // QuaternionX .. W itself). One finding per record; `index` = the
    // record's slot. Readers resolve the tags as stored.
    NeutralAttributeInvalid,

    // A phase's function has the wrong shape: the operand lists don't
    // match the kind's declared shape or the type tag is unknown; a Split
    // on an Authored expression; a Combine with inputs on a Computed
    // expression no phase of which a PSD definition lists, checked only off
    // a whole asset (each `field` = functionTypes); a Combine on an
    // Authored phase naming an input whose
    // owner is Computed (`reference` = that input, `subIndex` = its
    // position, `field` = inputPhaseIds). `object` = the phase, `index` =
    // its slot. The owner-typed
    // rules abstain on a phase whose owner or whose input's owner is
    // unresolved or typed Invalid.
    ExpressionFunctionShape,
    // An object owned through an OwnedList sequence (a phase) is listed by
    // no owner (orphan, checked only off a whole asset) or more than once
    // (shared: by two owners, or twice in one owner's list, `reference` =
    // the second lister), or an owning sequence holds a null entry. The list a slot
    // holding no id retains is no owning sequence: it lists nothing and
    // holds no hole. An id of another kind than the sequence's Target is
    // ReferenceTargetMismatch's alone: the sequence does not list it.
    OwnershipListing,
    // An exported leaf phase (a Combine with no inputs) has no driving
    // control - nothing propagates value into it.
    ExpressionWithoutValueSource,
    // An expression's stored `types` cell is Invalid (unauthored) or outside
    // the enum; `index` = the expression slot. Checks that read an owner's
    // type abstain on it.
    ExpressionTypeInvalid,
    // A control named by two phases' drivingControlIds cells of the
    // asset: a control drives one phase. Every
    // later phase in walk order (fragments, phase slots) naming the first
    // phase's control reports: `object` = the control, `reference` = the
    // first phase, `index` = the reporting phase's slot, `field` =
    // drivingControlIds. A null cell is no reference.
    ExpressionDrivingControlDuplicate,
    // An Authored phase with no driving control and a Combine with no
    // inputs that nothing consumes - no function of the asset names it as
    // an input (a Split source, a Combine operand) and no PSD
    // definition lists it as a target: data no evaluation reaches. `object`
    // = the phase, `index` = its slot, `field` = drivingControlIds.
    // Abstains on a phase whose owner is unresolved or typed Invalid.
    // Checked only off a whole asset, and apart from
    // ExpressionWithoutValueSource: an exported such phase reports both.
    ExpressionOrphan,

    // An RBF solver whose distance method measures rotations (Quaternion,
    // SwingAngle, TwistAngle) names a joint with some but not all of the
    // rotation rows of the family that joint uses: EulerX .. EulerZ, or
    // QuaternionX .. QuaternionW when any of the joint's rows is a
    // quaternion row (another joint of the solver may use the other
    // family). A rotation-free joint, a detached row and a joint whose rows
    // mix the families (DeltaRowRepresentationMismatch) are not checked.
    // `object` = the solver, `reference` = the joint, `index` = solver,
    // `subIndex` = the joint's first rotation row.
    RBFRotationRowsIncomplete,
    // An RBF solver whose automaticRadiusModes cell is On lists fewer than two
    // poses: the automatic radius is the mean pairwise pose distance, which
    // no pair defines (`field` automaticRadiusModes); a solver without its
    // deltas is not checked. `object` = the solver, `index` = solver.
    RBFAutomaticRadiusUndefined,
    // An RBF solver whose automaticRadiusModes cell is On lists two or more poses
    // whose pairwise distances are all 0 under its distance method, so the
    // automatic radius - their mean - is 0 and every weight function
    // divides by it. The distance is the evaluator's: pose p's target is
    // column p of the delta matrix; Euclidean measures the stored rows as
    // one vector, the rotation-measuring methods one quaternion per joint
    // and rotation family - the joint's quaternion rows by component
    // wherever they sit, or its Euler triple converted under the
    // Descriptor's rotation convention, a component without a row the
    // identity's, the rows naming no joint one joint's - as its swing or
    // twist about the solver's axes cell under SwingAngle /
    // TwistAngle; a row of no rotation is not measured. Two targets that
    // differ only where the method is blind (a quaternion and its negation,
    // a twist under SwingAngle) are at distance 0. A solver holding a Euler
    // row under a convention RotationConventionInvalid reports and a solver
    // without its deltas are not checked. `field` automaticRadiusModes,
    // `object` = the solver, `index` = solver.
    RBFAutomaticRadiusDegenerate,
    // Warning: an RBF solver lists two or more poses whose targets, as
    // stored, are all equal: in every driver row every pose holds pose 0's
    // finite value, so no driver value tells the poses apart. The values
    // compare as floats (0 and -0 are one value). The stored values decide
    // under any configuration, where RBFAutomaticRadiusDegenerate is the
    // Error of the evaluator's distances under an automatic radius; a solver
    // that one reports is not reported here. Not checked: a solver off its
    // shape, without a row, without its deltas or with fewer than two poses,
    // and a solver whose
    // targets hold a non-finite value (NonFiniteValue's). `field` deltas,
    // `object` = the solver, `index` = solver.
    RBFPoseTargetsAllEqual,
    // An RBF solver whose automaticRadiusModes cell is Off stores a radius of
    // zero or below. Under a negative radius every weight function but the
    // Gaussian grows with the distance; the Gaussian squares the radius,
    // losing its sign, and a negative radius is reported under it all the
    // same. A positive radius passes however small. Checked in every chunk,
    // a chunk stating no LOD included, whatever the solver's poses write. Not
    // checked: the cell under On, where the radius is the automatic one and
    // the cell is not read; the cell beside an automaticRadiusModes cell that
    // RBFSolverConfigInvalid reports; a solver without a row, without a
    // pose or without its deltas; a non-finite radius, NonFiniteValue's.
    // `field` radii, `object` = the solver, `index` = solver, `measure` =
    // the radius.
    RBFRadiusNotPositive,
    // An RBF solver's configuration cell - solverTypes, distanceMethods,
    // functionTypes, normalizeMethods, automaticRadiusModes or axes (`field`
    // names the column) - is Invalid (the never-authored cell) or outside
    // its enumerators: every configuration cell is mandatory, whichever metric
    // reads it, except on a solver RBFSolverWithoutDeltas reports:
    // normalizeMethods and axes, which the evaluator alone reads, are not
    // checked there, and its automaticRadiusModes cell passes Invalid, the
    // mode a definition does not state (an RDF file states none), beside On
    // and Off. One finding per cell; `object` = the solver, `index` = solver.
    RBFSolverConfigInvalid,
    // An RBF control written by poses of two different RBF solvers of
    // one fragment, at any loaded LODs: a solver sums its own poses'
    // outputs, so poses of ONE solver sharing an output are not checked, and
    // a pose two solvers list counts as two writers. The later writer in
    // walk order (units, solver slots, the solver's rbfPoseIds row, the pose's
    // output columns) reports: `object` = the written control, `reference`
    // = the first writing solver, `field` = rbfPoses.outputRBFControlIds, `unitId`
    // = the reporting pose's unit, `index` / `subIndex` = its slot and
    // output column, stamped with the fragment holding the pose - the
    // solver's, else any other validated fragment (DNA scope). A null id is
    // no reference; a pose no validated fragment holds is not checked; a
    // solver without its deltas, and a solver or pose in a chunk stating
    // no LOD, writes nothing; two fragments' solvers writing
    // one control is DuplicateWriter's.
    RBFSolverOutputDuplicate,
    // The evaluated entries of the asset, across chunks and fragments,
    // depend on each other in a cycle whose entries are all active at one
    // LOD. An entry depends on another when it reads a control or a joint
    // transform slot the other writes - a slot per translation and scale
    // attribute, one rotation whichever representation a row names it in,
    // and a read of a whole translation or transform a read of each of its
    // slots: a delta block reads its controlIds and writes its rows'
    // slots; an RBF solver reads its driver rows' slots and the
    // inputControlIds of each pose it lists, and writes
    // their outputRBFControlIds; a twist or swing reads its inputJointIds'
    // rotation and writes its outputJointIds'; a constraint entry writes
    // the slots its attributes list of its constrained joint (a
    // direction entry's rotation tags alone) and reads its
    // targetWeightControlIds and the whole transform of each joint its targets,
    // and the up object its mode reads, compose through into the parent
    // frame of its constrained joint: the read joint's ancestor chain and
    // the parent's, each up to their deepest common ancestor, exclusive,
    // the whole chain of each when their roots differ, and the read joint's
    // whole chain, root included, when the constrained joint is a root (a
    // chain reaching no self-parented root reads nothing); a direction
    // entry also reads its own joint's translation; an ML ControlScatter or
    // TransformScatter operation reads the inputControlIds of each Gather its
    // dependency lists reach in its fragment (a Gather's own list carries
    // nothing) and writes its outputMLControlIds, or its (outputJointIds,
    // outputAttributes) slots; a PSD control reads its inputControlIds
    // and writes itself. An ML operation's read of a control is no edge
    // to an ML operation of its own chunk and fragment writing it, whatever
    // another chunk writes: the chunk runs its operations in the order
    // their lists derive, a Gather ahead of its writer reading the slot as
    // reset; a PSD
    // control's read of another is PSDControlDependencyChain's and no edge.
    // A GUI-to-raw mapping reads GUI controls, which no entry writes, so it
    // closes no cycle and enters none; blend shape channels and animated
    // maps write what no entry reads. A rig
    // acyclic entry by entry is valid however an evaluator fuses entries
    // into steps. An entry reading what it
    // writes is a cycle of one; a chain that does not close is legal. At
    // least one finding a strongly connected set of entries, not one a
    // cycle: a cycle sharing a slot with one walked first may close no back
    // edge of its own, and draws its finding once that one is repaired. One
    // finding per pair of entries, in either order and at any number of
    // LODs, on a back edge of a depth-first walk, seeded with the reading
    // entries in walk order (solvers, then twists and swings, then
    // constraints, then ML operations, then PSD controls, then delta blocks,
    // each by fragment, chunk, slot): `lod`
    // = the first LOD the
    // cycle stands at, `object` = the depending entry (a delta block by its
    // deltaGroupId), `reference` = the one it depends on, `unit` / `field` =
    // `object`'s table and the column it reads `reference`'s write through
    // (a constraint's joint reads: constrainedJointIds, the joint they
    // compose into; an ML operation's: mlGathers inputControlIds; a PSD
    // control's: psdControls inputControlIds; a delta block's: deltaBlocks
    // controlIds); no fragment identity and `unitId` 0, as the cycle spans chunks and
    // fragments. A listed pose is the entry of the first chunk stating some
    // LOD holding its id, in the solver's fragment, else in another
    // validated one. No edge: a null id, an id of another kind than a
    // driving control in a control cell, a pose no validated fragment
    // holds (its solver still reads its driver rows), the poses of a solver
    // without its deltas, which writes nothing, a solver slot without a key,
    // and an entry of a chunk stating no LOD, which reads and writes
    // nothing.
    EvaluationDependencyCycle,

    // A twist's / swing's stored `forms` cell is Invalid (unauthored) or
    // outside the enum; `object` = the twist or swing, `index` = its slot,
    // `field` = forms.
    TwistFormInvalid,
    SwingFormInvalid,
    // A twist's / swing's `axes` cell is Invalid (unauthored) or outside
    // X .. Z; `object` = the twist or swing, `index` = its slot, `field` =
    // axes.
    TwistAxisInvalid,
    SwingAxisInvalid,
    // A twist's / swing's output joint is listed twice: an output receives
    // one fraction of the angle. The later listing reports (a null id is no
    // reference); `object` = the twist or swing, `reference` = the joint,
    // `index` = its slot, `subIndex` = the position, `field` =
    // outputJointIds.
    TwistOutputNotDistinct,
    SwingOutputNotDistinct,
    // A twist's / swing's inputJointIds row lists more than one joint: an
    // entry reads one driver (none is legal - the entry drives nothing).
    // `object` = the twist or swing, `index` = its slot, `subIndex` = the
    // number listed, `field` = inputJointIds.
    NumTwistInputs,
    NumSwingInputs,
    // Two entries of the fragment's twist and swing tables - two twists,
    // two swings, or one of each, in any chunks - list one output joint and
    // are both active at some LOD (their chunks' sets meet; an entry of a
    // chunk stating no LOD is active nowhere): an output joint has one writer per
    // LOD, whatever the evaluator does with a second. One finding per pair
    // of such entries, whatever chunks hold them: `object` = the entry of
    // the lower id (between equal ids the twist, then the lower slot, then
    // the lower chunk), `reference` = the other, `unit` = the first's
    // table, `index` = its slot, `subIndex` = its first position listing
    // the joint, `unitId` = its chunk, `lod` = the lowest LOD both are
    // active at, `field` = outputJointIds. A null id is no reference.
    TwistSwingOutputDuplicate,

    // A constraint entry's `attributes` list is malformed: empty (`subIndex`
    // 0), a tag outside TranslationX..ScaleZ, a tag listed again (each
    // repeat), a tag of the other rotation representation than the one
    // listed first (each such tag), a quaternion not listed whole (its
    // first position), or a translation or scale tag on an aim entry. One
    // finding per offence; `object` = the entry, `index` = its slot, `unit`
    // = the table, `field` = attributes, `subIndex` = the position. A
    // position reported here claims no slot, and a quaternion claims its
    // four slots only when listed whole.
    ConstraintAttributesInvalid = 47,
    // A constraint's configuration cell is Invalid (the never-authored
    // cell) or outside its enumerators: `offsetSources` on either table
    // (BindPoseTargetOffsets on an aim entry included), a transform
    // entry's `interpolationModes` when
    // the entry lists a rotation attribute (unread otherwise, so not
    // checked), an aim entry's `worldUpModes`. One finding per cell; `object`
    // = the entry, `index` = its slot, `unit` / `field` = the column.
    ConstraintConfigInvalid,
    // A (joint, attribute) slot with two absolute writers, one of them a
    // constraint, whatever LODs either is active at (activity is not
    // consulted, unlike TwistSwingOutputDuplicate): a joint's attribute has
    // one writer at every LOD. A quaternion claim collides with any Euler
    // claim on the joint and an Euler claim with any quaternion claim (one
    // rotation, two representations). The constraint entries claim first,
    // in walk order (fragment, chunk, table - transformConstraints then
    // directionConstraints - then slot, then list position); a later claim
    // reports with `unit` = its table, `field` = attributes, `index` = its
    // slot, `subIndex` = the position. A twist's or swing's output joint
    // (the whole rotation; `field` = outputJointIds) or an ML transform
    // scatter's output cell (`field` = outputAttributes) on a claimed slot
    // then reports with `unit` = twists / swings / mlTransformScatters,
    // `index` = the entry or row, `subIndex` = the position. Every finding
    // carries `object` = the joint, `reference` = the constraint holding
    // the slot (its kind names its table), `unitId` = the reporting chunk. A
    // null id is no reference.
    ConstraintOutputDuplicate,
    // A delta block row addresses a (joint, attribute) slot a constraint
    // claims - exact per attribute, with the representation rule of
    // ConstraintOutputDuplicate, so a skipped element keeps its row: the
    // constraint is the exclusive writer of the attributes it lists.
    // `object` = the constraint, `reference` = the joint, `unit` =
    // deltaBlocks, `unitId` = the block's chunk, `index` = the block,
    // `subIndex` = the row, `field` = jointIds. Checked across chunks; a row
    // whose attribute is outside the enum is UnknownDeltaGroupAttribute's.
    ConstraintOutputRowDuplicate,
    // An aim entry's direction cell is not a unit vector within 1e-3 of
    // norm 1 (the zero vector included) - `aimVectors`, `upVectors`, and
    // `worldUpVectors` under ObjectRotation - or its aim and up vectors,
    // both unit, are parallel within that tolerance (the |cos| of their
    // angle above 1 - 1e-3; reported on upVectors). `object` = the entry,
    // `index` = its slot, `unit` = directionConstraints, `field` = the column,
    // `measure` = the norm, or the |cos| for the parallel pair.
    ConstraintAimVectorInvalid = 52,
    // An aim entry under Object or ObjectRotation whose upObjectJointIds
    // cell is null: no joint supplies the up direction (a dangling id is
    // DanglingReference's). `object` = the entry, `index` = its slot,
    // `unit` = directionConstraints, `field` = upObjectJointIds.
    ConstraintUpObjectAbsent,
    // A phase one of a PSDDefinition's triplets gives the complex, target
    // or corrective role doesn't carry what that role requires: a complex
    // or corrective phase a Combine with inputs on a Computed expression, a
    // target phase a Combine on an Authored one. `object` = the
    // definition, `reference` = the phase, `index` = the definition's
    // slot; a complex phase its triplets by position repeat reports once.
    // Abstains on a phase whose owner is unresolved or typed Invalid; a
    // null or dangling cell is DanglingReference's.
    PSDDefinitionFunctionType,
    // The phase a PSD control drives (its net's output) is owned by an
    // expression that is not a corrective: no phase of it sits in a PSD
    // corrective list or is a Split whose source chain ends in one.
    // `object` = the control, `reference` = the driven phase, `unitId` /
    // `index` = the control's unit and slot. Abstains on an asset holding no
    // PSD definition, on a control driving no phase and on a phase whose
    // owner is unresolved or typed Invalid. Checked only off a whole asset.
    PSDControlOutputType,
    // A PSD control lists a PSD control among its inputControlIds - itself,
    // or one of any chunk or fragment of the asset - and both are active at
    // some LOD, each one's activity read as EvaluationDependencyCycle reads
    // an entry's: a net's inputs are controls no net writes, so no net
    // reads what another computes. One finding per such cell: `object` =
    // the reading control (null for a slot without a key), `reference` =
    // the input, `unitId` / `index` = the reader's unit and slot, `subIndex` =
    // the cell's position, `field` = inputControlIds. An id no PSD control
    // table of the asset holds is no chain (DanglingReference's subject).
    PSDControlDependencyChain,
    // An animated map whose conditional rows sit in two or more
    // animatedMapMappings units of one fragment: a map's rows live in one
    // unit; several rows of one map inside that unit are
    // its band.
    // The map's first row in walk order (units by ascending id, row slots)
    // claims its unit; every row of the map in a later unit reports:
    // `object` = the map, `reference` = the first row's controlId (null
    // when unauthored), `field` = animatedMapMappings.animatedMapId,
    // `unitId` / `index` = the reporting row's unit and slot, `subIndex` = the
    // first unit. Activity is not consulted; a null animatedMapId is no
    // reference; two fragments writing one map is DuplicateWriter's.
    AnimatedMapOutputDuplicate,

    // The fragment's descriptor coordinate system does not span three axes
    // (a zero-determinant basis). The unauthored descriptor (the
    // default-constructed value, itself non-spanning) is a finding only on a
    // fragment holding data read against the rig's coordinate system - ML
    // transform scatter ops, whose per-op convention converts into the
    // rig's; otherwise it is not validated. `field` = coordinateSystem.
    CoordinateSystemInvalid,
    // The fragment's descriptor translationMeasure names no measure (neither
    // CM nor M). The unauthored one (Invalid) is a finding only on a fragment
    // whose transform scatter op writes a translation row; any other is one
    // on every fragment. `field` = translationMeasure.
    TranslationMeasureInvalid,
    // The descriptor's Euler convention is not readable: rotationMeasure is
    // neither Degree nor Radian, rotationSequence is outside xyz .. zyx, or
    // a rotationSigns component is neither negative nor positive. The
    // unauthored measure (Invalid) and signs (no component signed) are
    // findings only on a fragment that stores Euler rotation - a delta
    // group, RBF solver or transform scatter row tagged EulerX .. EulerZ, or
    // a joint's neutral rotation / a SplitJoint's rotation whose record
    // resolves to the Euler family and is authored (a stored Euler tag, or a
    // non-zero triple); any other unreadable value is one on every fragment
    // (the unauthored sequence is xyz). One finding per field; `field` names
    // it.
    RotationConventionInvalid,
    // Two fragments author conflicting conventions; `field` names which
    // (coordinateSystem / translationMeasure / rotationMeasure /
    // rotationSequence / rotationSigns / faceWindingOrder / numLODs).
    // Checked among the fragments of one asset against its first authoring
    // fragment (`object` null), and - numLODs aside - among the resident
    // fragments of the assets a composition's cells name against their
    // first authoring fragment (`object` = the composition, `index` = its
    // slot; a member fragment disagreeing with its own asset reports under
    // both); two assets no composition relates may differ. Convention
    // fields are compared only between fragments that author them; stamped
    // with the disagreeing fragment; DNA-scope validation only (a single
    // fragment has nothing to disagree with).
    DescriptorMismatch,

    // The same PersistentId is defined more than once across the validated
    // set - an entry lives in exactly one owner chunk of one fragment, so a
    // second definition (another chunk, or another fragment of the DNA)
    // makes resolution ambiguous. Within an asset every later sighting in
    // frame order reports; for an id two assets define, the later asset's
    // first sighting. `object` carries the id, `field` the table of the
    // reporting sighting.
    DuplicateDefinition,
    // Two fragments of the DNA hold one partition, the (assetId,
    // fragmentId) pair: a lookup by the pair reaches the first alone. One
    // finding per fragment `find` does not reach, whatever ids and
    // databaseIds the two carry (an id both define is DuplicateDefinition's
    // beside it) and whether the structural gate passed them: stamped with
    // the pair, `index` the number of the DNA's earlier fragments holding
    // it, `object` null. Checked of the DNA as held, whatever a filtered
    // DNA::save would shed. DNA-scope validation only.
    DuplicatePartition,
    // An object outside the joint transform - a control of any kind, an
    // animated map - is written by two fragments of its asset: a gui-to-raw
    // mapping's rawControlId, an RBF pose's or ML control scatter's
    // outputRBFControlIds / outputMLControlIds, an animated map mapping's animatedMapId. Joint
    // attributes compose across writers; every other written object has one
    // writing fragment; a blend shape channel's driver is a cell of its own
    // table, so its writer is the fragment defining it. Writers within
    // one fragment are not reported here; an entry of a chunk stating
    // no LOD and an RBF solver without its deltas write nothing; RBF poses
    // of two solvers sharing an output are RBFSolverOutputDuplicate's.
    // DNA-scope validation only.
    // Stamped with the later writer's fragment; `reference` carries the
    // first writer's fragment identity (its database, asset and fragment
    // ids; the object half null),
    // `object` the written id, `field` the later writer's column, `unitId` its
    // chunk, `index` / `subIndex` its row.
    DuplicateWriter,
    // Warning: one joint's rotation is written at one LOD from two
    // fragments whose order the data does not give. A rotation writer is a
    // delta block's rotation row (either family), a twist's or swing's
    // output joint or an ML transform scatter's rotation output, its unit
    // the table's unit holding it; rotations compose in order, the fragment
    // whose joint table holds the joint first (whatever fragment assigned
    // its id), so two units' writes are unordered when the units are active
    // at one LOD and both sit in fragments that do not hold the joint, or
    // when each of two units writes a joint the other's fragment holds and
    // the other writes too. An evaluator then applies them in (asset id,
    // fragment id) order. Units sharing no active LOD never compose and
    // are no finding. One finding per joint and further fragment, against
    // the earliest fragment with a unit it shares a LOD with, and one per
    // such pair of units, stamped with the later fragment by id: `object` =
    // the joint (of the pair, the later fragment's own), `reference` = the
    // earlier fragment's writer (the block's group, the twist, the swing,
    // the scatter's operation), `unit` / `field` / `unitId` / `index` /
    // `subIndex` = the later fragment's writer of the joint - its table,
    // column, chunk, entry and row. A fragment writing a joint another
    // holds is ordered after it and is no finding; writers within one
    // fragment are not reported here; an entry of a chunk stating no
    // LOD writes nothing. DNA-scope validation only.
    JointRotationWritersUnordered,
    // A fragment's stored next-ordinal counter for an ObjectType is not
    // past an own-tagged identity it defines: the next grow of a table of
    // that type would assign that ordinal again, a duplicate identity.
    // `object` carries the id, `field` its table, `index` the counter.
    OrdinalCounterBehind,
    // A keyed table's ordinalToSlot directory disagrees with its ids: a
    // mapped ordinal leads to a slot whose id is not that ordinal of the
    // table's own type, an own-tagged id's ordinal does not lead back to
    // its slot, or a slot holds no id - an entry no key reaches. Keyed
    // lookups through the table resolve to the wrong entry or miss. `field`
    // names the table, `index` the slot, `subIndex` the ordinal, `object`
    // the fragment's own id of that ordinal - the entry the cell or the id
    // belongs to, so a scope selecting it sees the finding - and
    // `reference` the id found at a mapped slot (null for a slot past the
    // ids or holding no id). A slot holding no id reports for itself, with
    // `object` null and `subIndex` 0.
    SlotMapInconsistent,
    // A joint cannot reach a root by walking parents: a parent cycle, a
    // null parent on a joint that is no root, or a parent no validated
    // fragment holds - the last checked only off a whole asset, the chain
    // going on outside the set otherwise. Not checked where
    // NumJointHierarchyRoots reports.
    JointHierarchyUnreachable,
    // An expression phase participates in an inputPhaseIds cycle - there
    // is no evaluation order for it. `object` / `reference` carry the
    // back-edge.
    ExpressionGraphCycle,
    // An ML operation participates in a dependencyOperationIds cycle.
    MLOperationDependencyCycle,
    // A ControlScatter output a Gather reads where, at a LOD the fragment
    // declares, the read lies on a cycle of such reads and dependency lists
    // through operations of two or more chunks, every one active at that
    // LOD: an entry of a Network's, WeightedSum's or scatter's list names an
    // operation of its own chunk or of a chunk whose set holds every LOD of
    // its own, a Gather so named from another chunk reading its controls as
    // an operation of the naming chunk beside its own; an entry of a
    // Gather's list, and one naming no such operation, carry nothing. Every
    // read of such a cycle is reported, its writer and Gather of one chunk
    // or of two. A cycle inside one chunk is not reported: its operations
    // run in the order their lists derive, a Gather ahead of its writer
    // reading the slot as reset; one of dependency lists alone is
    // MLOperationDependencyCycle's. The check reads the strongly connected
    // set of operations and controls a read lies in, so a read on a cycle
    // inside one chunk that shares an operation or a control with one
    // crossing chunks, directly or through other cycles, is reported too:
    // RigLogic 5 refuses that rig for the cycle crossing chunks. Not
    // checked: a reader outside the ML tables or in another fragment, an
    // output that is no ML control, an
    // operation its chunk configures by two entries or more
    // (MLOperationConfigurationDuplicate's), one whose id two slots of the
    // fragment hold (DuplicateDefinition's), and a fragment whose graph of
    // these reads does not fit a 32-bit numbering: 2^32 - 2 nodes (written
    // controls, operations, Gathers named across chunks and Gathers reading
    // a written control) or edges (list entries, scatter positions, the
    // Gather inputs reading them, one per Gather reading them and one per
    // name across chunks) or more.
    // Where the evaluator refuses
    // the unit for another reason the finding may stand or not: a list of
    // an operation of unknown type carries, an entry naming across an
    // operation that is no Gather carries whatever its type, and an entry of
    // any of the five ML tables counts towards an operation configured
    // twice. A cycle at a LOD of the
    // fragment an asset's composition never selects is reported, though that
    // composition evaluates it. An entry writes, or reads, for the operation
    // of its own chunk it configures.
    // `object` = the scatter's operation, `reference` = the Gather as
    // stored, `field` = mlControlScatters.outputMLControlIds, `index` = the
    // scatter's entry, `subIndex` = the output's position, `unitId` = the
    // entry's chunk, `measure` = the Gather's own chunk, exact up to chunk
    // 16777216 (a float); one finding per entry, position and Gather, at
    // however many LODs, and through however many chunks gathering it
    // again, the cycle stands.
    MLOperationControlCycle,
    // An ML operation's `types` cell is not a known kind, so no unit holds
    // its configuration. `index` = op slot.
    MLOperationTypeInvalid = 73,
    // The configuration codes carry `unit` = the configuration unit
    // (mlNetworks / mlGathers / mlWeightedSums / mlControlScatters /
    // mlTransformScatters) and `field` = mlOperationId.
    //
    // An ML operation of a known type has no configuration row in its own
    // chunk of the unit its type selects (a row in another chunk or fragment
    // configures nothing). `object` = the op, `index` = op slot, `unitId` = its
    // chunk.
    MLOperationConfigurationMissing,
    // A second configuration row of the op's chunk names an operation the
    // chunk already configures; the first row is the op's. `object` = the op,
    // `index` = the row, `unitId` = its chunk.
    MLOperationConfigurationDuplicate,
    // A configuration row names no operation (a null mlOperationId), an
    // operation of another type than its unit configures, or an operation
    // held in another chunk or fragment; a row naming an op the asset does
    // not hold is DanglingReference's. `object` = the named op (null for none),
    // `index` = the row, `unitId` = its chunk.
    MLOperationConfigurationOwnerInvalid,
    // An ML operation depends on an op whose `mlGraphIds` cell names another
    // graph (both cells non-null; a detached op names no graph). `reference`
    // carries the dependency, `subIndex` its list position.
    MLOperationDependencyOutsideGraph,
    // An ML network layer's payload disagrees with its declared matrix
    // shape: weights is not numInputs * numOutputs cells, or biases is
    // authored but not one per output unit. `index` = network slot,
    // `subIndex` = layer.
    MLNetworkLayerShapeMismatch,
    // The network codes - MLNetworkWithoutLayers, MLNetworkLayerDimensionZero,
    // MLNetworkLayerActivationInvalid, MLNetworkLayerInputMismatch - carry
    // `object` = the row's operation, `index` = the row and, per layer,
    // `subIndex` = the layer.
    //
    // A network row has no layers: nothing to evaluate, no output width.
    MLNetworkWithoutLayers,
    // A layer's numInputs or numOutputs is 0 (`field` names which); a
    // zero numInputs is this code's alone, the width checks skip it.
    MLNetworkLayerDimensionZero,
    // A layer's activationFunction is Invalid (unauthored) or outside the
    // enum (`field` activationFunction), or is LeakyReLU with an empty
    // activationParams - its slope is the first entry (`field`
    // activationParams).
    MLNetworkLayerActivationInvalid,
    // A layer's numInputs is not the width feeding it (`field`
    // numInputs): the previous layer's numOutputs, or for the first layer
    // the sum of the widths the Network op's dependencies produce - checked
    // for a Network op with a configuration row whose dependencies every
    // one resolve to a producing op. An empty dependency list feeds width
    // 0; a null entry names nothing and adds none. A producing op's width
    // is what a consumer reads of it: a Gather's inputControlIds length, a
    // Network's last layer numOutputs, a WeightedSum's first named
    // dependency's width (0 when it names none); a Gather or Network without
    // a configuration row or a network without layers has none and the
    // consumer abstains.
    MLNetworkLayerInputMismatch,
    // An ML operation - a Network, WeightedSum or scatter - depends on an op
    // that produces no vector: a scatter, or an op of unknown type (itself
    // MLOperationTypeInvalid's). A Gather's own dependencies are not checked.
    // A dependency resolving to no op is DanglingReference's.
    // `object` = the op, `reference` = the dependency, `index` = op slot,
    // `subIndex` = its list position, `field` = dependencyOperationIds.
    MLOperationDependencyTypeMismatch,
    // A ControlScatter or TransformScatter op names no dependency or more
    // than one (a null entry names nothing): a scatter reads exactly one
    // producer's output vector. `object` = the op, `index` = op slot,
    // `subIndex` = the number named, `field` = dependencyOperationIds.
    NumMLScatterDependencies,
    // A weighted-sum row's weights are not one per contribution of the
    // WeightedSum op it names - every listed dependency, resolving or not,
    // is one contribution. `field` = weights, `object` = the op, `index` =
    // the row, `unitId` = its chunk.
    MLWeightedSumShapeMismatch,
    // A WeightedSum op's named dependency produces a width other than its
    // first named dependency's - the op's own output width; checked when that
    // first dependency resolves and produces, over every later one that does
    // (MLOperationDependencyTypeMismatch and DanglingReference own the rest).
    // `object` = the op, `reference` = the dependency, `index` = op slot,
    // `subIndex` = its list position, `field` = dependencyOperationIds.
    MLWeightedSumWidthMismatch,
    // A transform scatter op's convention is unauthored or degenerate: its
    // coordinateSystem does not span three axes, a rotationSigns component
    // is neither negative nor positive - the zero-init value of either
    // included, since the convention is mandatory per op (unlike the
    // descriptor's, whose exact default abstains without a reader) - its
    // rotationSequence is outside xyz .. zyx, or its translationMeasure or
    // rotationMeasure names no measure. `field` names which, `object` = the
    // op, `index` = the entry's slot in its mlTransformScatters unit.
    MLTransformScatterConventionInvalid,
    // A scatter row reads a position at or beyond the width the operation's
    // one named dependency, a producing op, produces. An operation whose
    // consumed producer has no width is not checked here; every such shape
    // is another code's finding, on the scatter or on the WeightedSum along
    // the chain that names the offender: no or two dependencies
    // NumMLScatterDependencies's, a scatter or unknown-typed dependency
    // MLOperationDependencyTypeMismatch's, a dangling one
    // DanglingReference's, a layerless network MLNetworkWithoutLayers's, the
    // scatter's or a Gather or Network producer's missing row
    // MLOperationConfigurationMissing's, a WeightedSum chain closing on
    // itself MLOperationDependencyCycle's. `field` = sourceIndices, `object`
    // = the scatter op, `reference` = the producing op, `index` = the
    // scatter's row, `subIndex` = the position's index, `unitId` = the row's
    // chunk. Several positions may read one output: a copy.
    MLScatterSourceIndexRange,
    // Two entries of one scatter type in the fragment write one location - a
    // joint's component (its translation, its rotation, Euler and quaternion
    // attributes alike, or its scale) for the transform unit, an output
    // control for the control unit - in any chunks, or one entry lists one
    // (joint, attribute) or one control twice. An entry is one writer: the
    // attributes of a component it lists in several positions are one
    // writer's. A location has one writer per fragment, whatever LODs the
    // writers are active at (activity is not consulted), except that two
    // writers whose chunks share no LOD are not paired. One finding per pair
    // of such entries, however many attributes of the component each lists:
    // `object` = the operation of the lower id (between equal ids the lower
    // slot, then the lower position, then the lower chunk), `reference` =
    // the other's, `index` = the first's slot, `subIndex` = its first
    // position listing the location, whose joint and attribute name the
    // joint and the component, `unitId` = its chunk; and one per repeat
    // within an entry, `subIndex` = the repeating position. `object` =
    // `reference` names one operation's entries, in one chunk or two.
    // `field` = the unit-qualified outputs column, `lod` = the lowest LOD
    // the entries' chunks share. A null id is no reference.
    MLScatterOutputDuplicate,

    // Mesh geometry CSR integrity: faceOffsets / faceLengths are not
    // parallel (`field` faceOffsets), or a UV set pool differs in length
    // from set 0 (`field` uvs, `subIndex` = the first such set).
    MeshGeometryColumnLength,
    // A face span leaves faceVertexLayoutIndices, a face entry indexes
    // outside vertexLayouts (without layouts: names no vertex), or a layout
    // component indexes outside its (non-empty) pool - for uvIndex the
    // shortest UV set; a vertex index is bound by the entry's position pool,
    // without one by the mesh's numVertices. First offender per mesh entry
    // per scan.
    MeshGeometryIndexRange,
    // A mesh geometry entry's uvSetIds names no set at a position (null) or
    // names one set twice - a pool belongs to exactly one set; `object` =
    // the mesh, `index` = the entry, `subIndex` = the offending position.
    MeshUVSetIdInvalid,
    // A shader input samples a UV set that the geometry entry of a mesh the
    // shader is assigned to does not carry; the shader and the mesh may live
    // in other fragments of the asset. Located at the assignment:
    // stamped with its fragment, `unitId` = its chunk, `index` = its position
    // in that chunk's assignments; `object` = the shader, `reference` = the
    // mesh, `subIndex` = the input. A null uvSetId, an entry carrying no
    // sets and a dangling assignment abstain.
    ShaderInputUVSetAbsent,
    // Skin CSR integrity: the weights / jointIds pools differ in length
    // (`field` weights), or the influence entry count is not the mesh's
    // numVertices (`field` influenceOffsets, `subIndex` = that count).
    SkinWeightColumnLength,
    // A vertex's influence span leaves the weight / joint pools.
    SkinWeightIndexRange,
    // A skin weight is outside [0, 1] beyond float-noise tolerance.
    // `measure` carries the value.
    SkinWeightRange,
    // Warning: a skinned vertex's weights do not sum to 1 (tolerance 1e-3;
    // zero-influence vertices are unskinned by design and not validated).
    // `measure` carries the sum.
    SkinWeightSumNotNormalized,
    // Warning: the same joint influences one vertex more than once.
    SkinWeightDuplicateJoint,
    // Blend shape target CSR integrity: the deltas / vertexIndices pools
    // differ in length (`field` vertexIndices).
    BlendShapeTargetColumnLength,
    // A target span leaves the delta pools, or a vertexIndices entry is
    // not below the mesh's numVertices.
    BlendShapeTargetIndexRange,
    // The geometry pool codes - MeshGeometryPoolUnpacked,
    // SkinWeightPoolUnpacked, BlendShapeTargetPoolUnpacked,
    // BlendShapeTargetVertexOrder - carry `object` = the mesh and `index` =
    // the entry; first offender per entry. The three ...PoolUnpacked codes
    // are one rule: a span does not begin where the previous one ends (the
    // offsets are not the exclusive prefix sum of the lengths; `field` the
    // offsets column, `subIndex` = the span, whose offset against that end
    // tells an overlap from a gap), or the pool is not as long as the spans
    // together (`field` the pool column, `subIndex` = the span count). It
    // is checked whether or not a span leaves the pool - that span is the
    // pool's ...IndexRange finding as well - so a pool that is not packed
    // reports under Shapes alone.
    //
    // faceOffsets and faceLengths over faceVertexLayoutIndices.
    MeshGeometryPoolUnpacked,
    // influenceOffsets and influenceLengths over weights, one span per
    // vertex.
    SkinWeightPoolUnpacked,
    // targetOffsets and targetLengths over vertexIndices, one span per
    // target.
    BlendShapeTargetPoolUnpacked,
    // A target's vertexIndices are not ascending; `subIndex` = the pool
    // position smaller than its predecessor. Equal neighbours and the order
    // across targets are not checked.
    BlendShapeTargetVertexOrder,
    // A mesh's declared count differs from the payload resident beside it,
    // wherever in the asset that payload lives: `field` names the
    // column, `object` = the mesh, `index` = its slot, `subIndex` = the
    // payload's count - the position pool's length, the UV pool's, the face
    // count, the widest skin influence span (a cap: only a span above it
    // reports). An empty pool and a skin entry over no vertex (or none at
    // all) abstain, so a declared count beside no payload stands alone; a
    // zero beside a resident payload is a difference like any other.
    MeshCountMismatch,

    // A split-map mask's weights column is not one entry per vertex of its
    // mesh: its length differs from the mesh's numVertices (`object` = the
    // mesh, `index` = the mask entry, `subIndex` = that count). An Error,
    // unlike the editor-data NumMeshSymmetryVertices: the runtime reads a
    // mask per vertex.
    SplitMapMaskColumnLength,

    // A float store carries a non-finite value (NaN / Inf) - it survives
    // conversion and merge and only detonates at evaluation or compare
    // time. Every stored float is checked but skin weights (SkinWeightRange
    // reads NaN as out of range) and the unused slot of a Euler-stored
    // rotation. `field` names the column, `measure` carries the value.
    // First offender per column per entry; a network layer's columns
    // address the layer (`index` = the network row, `subIndex` = the
    // layer); a constraint's `targetOffsets` record addresses the target
    // (`subIndex` = its position), an `offsets` record its element.
    NonFiniteValue,

    // A CoActive reference points at an object that is not active at a LOD
    // where the referring entry is - the shape LOD pruning bugs take: a
    // target held in a chunk whose set (`dna3algo::lodsOf`) misses a LOD
    // the referrer's holds. A referring entry is active where its owner
    // is (the keyed entry's id, the record's OwnerRef column); an entry
    // without a per-LOD owner - a null, unresolved or rig-global one -
    // where the unit holding it places it: the LODs that unit is active at. An
    // OwnerRef cell delivered without an owner - a delta block's rows and
    // columns, which name their own entry's owner, or a cell of a keyed
    // slot without an id - is validated against that placement, the owner
    // cell AuxiliaryEntryOutsideOwnerUnit holds to its owner's unit and the
    // one MLOperationConfigurationOwnerInvalid holds to an ML configuration
    // row's operation unit aside: there the entry is active where its
    // owner is. Neither this code nor ObjectActiveBeyondUse is reported
    // over the fragments of an asset one of which reports
    // LODSetPoolUnpacked or LODSetInvalid; a referrer active everywhere or
    // nowhere reports nothing. The schema declares CoActive on every
    // reference from a Partitioned unit to an object of a Partitioned
    // table but the owner cell of a mesh's auxiliary record. `object` = the
    // owner the entry is attributed to (null for an ownerless entry),
    // `reference` = the target, `lod` = the lowest violating LOD, `unitId`
    // = the referring cell's unit.
    InactiveReferenceAtLOD,
    // An auxiliary entry sits in another unit than its owner: a keyless
    // Partitioned unit holds each entry at the unit id of the table unit
    // holding the object the entry's owner cell names (its record's scalar
    // OwnerRef, or without one its OwnerRef anchor column) - a joint's
    // visual-metadata and symmetry entries, a mesh's geometry, skin, blend
    // shape target, symmetry, shader assignment and skin transfer records.
    // The unit ids alone decide, in a chunk stating no LOD as in any other,
    // whatever fragment of the asset holds the owner.
    // `object` = the owner, `unit` / `field` = the entry's unit and owner
    // column, `unitId` = the entry's unit, `index` = the entry, `subIndex` =
    // the owner's unit. Not reported: an owner in a Singleton table; a
    // null, unresolved, wrong-kind or foreign owner cell (the reference
    // codes'); a unit the base schema does not declare; an ML configuration
    // row (MLOperationConfigurationOwnerInvalid's); a delta block's rows
    // and columns - the block is its rig-global group's - held to their
    // unit's LODs by InactiveReferenceAtLOD.
    // A keyed object naming its owner is no auxiliary entry: a mesh region
    // has an activity of its own, so one in a chunk stating no LOD naming
    // a mesh elsewhere reports nothing, where an auxiliary entry there
    // reports.
    AuxiliaryEntryOutsideOwnerUnit,
    // A GUI-to-raw mapping entry's GUI or raw control is stored in another
    // unit than the entry and InactiveReferenceAtLOD does not report the
    // cell: an entry, its GUI control and its raw control share one unit,
    // so a GUI control and a raw control it drives leave at the same LOD.
    // Reported here: a control at another unit whose set holds every LOD
    // the entry's does, and a control at any other unit than an entry in a
    // chunk stating no LOD; and, over the fragments of an asset one of
    // which reports LODSetPoolUnpacked or LODSetInvalid, a control at any
    // other unit than the entry. The units are compared by id across the
    // fragments of the asset. A null id, an id resolving to no object of
    // the validated set and one of another kind than the cell's Target are
    // not reported here (DanglingReference's and ReferenceTargetMismatch's).
    // One finding per cell: `field` = guiControlId or rawControlId,
    // `object` = the entry's GUI (its guiId), `reference` = the control,
    // `unitId` = the entry's unit, `index` = the entry, `measure` = the
    // control's unit.
    GUIToRawMappingUnitMismatch,
    // Warning: in one run of a GUI-to-raw pair an entry's band shares more
    // than one input with a band stored before it in the run: it never
    // adds there, so which of the two stands first is the value. `object`
    // = the entry's GUI, `reference` = the raw control, `field` =
    // guiToRawMappings.rawControlId, `unitId` / `index` = the unit and the
    // entry, `subIndex` = the earliest entry of the run sharing more than
    // one input with it.
    GUIToRawBandOverlap,
    // Warning: an entry's band shares an input with a band of an earlier
    // run of its pair in the unit - two bands that only meet at an end of
    // each where both add 0 excepted: both are read there and what they
    // add sums, where one run would add the first alone, so the entries
    // standing between the two runs are the value. Addressed as
    // GUIToRawBandOverlap, `subIndex` = the earliest entry sharing such an
    // input. Remove reports the code through its sink when it refuses
    // with GUIToRawRunRefused, `index` and `subIndex` then the two entries
    // of that refusal.
    GUIToRawRunSplit,
    // Warning: an entry of a Partitioned keyed table is active at its need -
    // the highest LOD the references to it need it at - and a LOD above it:
    // stored in a chunk whose set ends at its need, no reference to it would
    // turn InactiveReferenceAtLOD. A reference is one that code reads and
    // needs its target up to the LOD its referrer is active at; a cell that
    // code does not read - one declaring no CoActive (an expression phase's
    // driving control), one of an entry in a chunk stating no LOD - needs
    // nothing, and neither does an entry's reference to itself. Not
    // reported: an entry no such reference names (a solver, a twist, a
    // control only a phase reads), one in a chunk stating no LOD, and a
    // Singleton table's. The need is read over every unit of the asset's
    // validated fragments, whatever the scope admits, and the code is
    // reported only off a whole asset.
    // `object` = the entry, `unit` = its table, `unitId` = its unit, `index` =
    // its slot, `subIndex` = the coarsest LOD a reference needs it at.
    ObjectActiveBeyondUse,

    // A PSD control shares no input with the complex pose of the definition
    // its output drives (the one dna3algo::psdDefinitions delivers it
    // with). The inputs are
    // control ids, each validated through the expression it drives (driving
    // controls invert 1:1): none is a complex-pose member, a Split whose
    // chain of sources passes through one, or a corrective - driven itself
    // or ending such a chain - whose own complex pose the driven pose
    // contains: the control computes a different combination. A Split the driven pose
    // lists stands for the phase its chain ends in, and a corrective it
    // lists - directly or as such an end - for the members of that
    // corrective's complex pose, at any depth, so a net of base controls
    // agrees with a pose layered on correctives.
    // `object` = the control, `reference` = the driven definition, `field`
    // = inputControlIds. Validated only when the output drives a definition,
    // the control authors inputs that drive expressions and the
    // definition's complex pose resolves (DNA-imported rigs author no
    // expressions and abstain), and only off a whole asset.
    PSDControlDefinitionAgreement,

    // Warning: a raw control no gui-to-raw mapping entry names (the RBF
    // pose and ML control scatter outputs write their own kinds). Validated
    // only when the asset authors gui-to-raw mappings at all (imports
    // without the mapping tier stay silent), and only off a whole asset.
    OrphanRawControl,
    // A control column with no single declared Target - DeltaBlock.controlIds,
    // BlendShapeChannel.controlIds, AnimatedMapMapping.controlId,
    // ExpressionPhase.drivingControlIds, PSDControl.inputControlIds,
    // RBFPose.inputControlIds, MLGather.inputControlIds, the two constraint
    // tables' targetWeightControlIds - holds a resolving id of a kind
    // outside the driving flavours (RawControl,
    // PSDControl, MLControl, RBFControl, ExtensionControl; a PSD control in
    // PSDControl.inputControlIds is PSDControlDependencyChain's): a GUI control or
    // a non-control object (a dangling id is DanglingReference's subject; a
    // column with a declared Target - an RBF pose's or ML control scatter's
    // outputRBFControlIds / outputMLControlIds - is ReferenceTargetMismatch's). `field` is the unit label and column
    // ("rbfPoses.inputControlIds": the bare column names repeat across
    // tables), `object` the owning entry's id (null for an anonymous entry),
    // `reference` the id, `index` the entry, `subIndex` its position in the
    // column.
    ControlReferenceTargetMismatch,
    // Warning: two entries of one table kind of one asset carry the same
    // non-empty name - consumers key objects by name within a kind, the
    // asset their namespace. `object` / `reference` carry the two ids,
    // `field` the table.
    DuplicateName,

    // A Partitioned unit, keyed or keyless, holds data at an id past the
    // `lodSpans` of the fragment's LOD sets, where no set places it and an
    // LOD filter keeps none - every populated Partitioned unit of a
    // fragment stating none; one issue per unit. `field` names the table
    // (null for a keyless type the dna3 schema does not label), `unitId`
    // the unit, `index` the ids of an id table, else the length of the
    // unit's first populated column.
    LODChunkBeyondDeclared,
    // The LOD sets' gap pool is not packed: `lodGapOffsets` or
    // `lodGapLengths` neither as long as `lodSpans` nor, with the other and
    // the pool, empty; `lodGapOffsets` not the exclusive prefix sum of
    // `lodGapLengths`; or `lodGaps` holding more or fewer gaps than their
    // sum, or none beside the two columns - a pool beside no stated set
    // included. `unit` = descriptor, `field` = the column out of
    // place (lodGaps for the pool's length), `unitId` = the first chunk out
    // of place (0 for a column's length, the number of chunks for the
    // pool's), `index` = the offset found there (the column's or the pool's
    // length). No set of that fragment is checked then.
    LODSetPoolUnpacked,
    // A chunk's span reaches a LOD at or past the descriptor's numLODs -
    // every span stating a LOD when it declares none. `unit` = descriptor,
    // `field` = lodSpans, `unitId` = the chunk, `lod` = its first LOD at or
    // past the declared count.
    LODSetBeyondDeclared,
    // A chunk's set has a second spelling: its span reversed (its first LOD
    // past its last) and not {1, 0}, the one spelling of no LOD, or {1, 0}
    // with gaps (`field` = lodSpans); or a gap reversed, not strictly
    // inside its span, or not past its predecessor in the chunk by a LOD at
    // least (`field` = lodGaps, `index` = the gap's position in lodGaps).
    // `unit` = descriptor, `unitId` = the chunk.
    LODSetInvalid,
    // Two chunks state one LOD set - equal spans and equal gaps; the empty
    // set, which any number of chunks may state, aside. `unit` =
    // descriptor, `field` = lodSpans, `unitId` = the later chunk,
    // `subIndex` = the earliest chunk stating the set.
    LODSetDuplicate,

    // A part's parent chain never reaches a root (a null parent): it runs
    // into a cycle, a self-parent included. Every part on or under the cycle
    // reports; a parent that resolves to no part ends the chain and is
    // DanglingReference's subject alone. `object` = the part, `index` = its
    // slot, `field` = parentIds. The forest may have any number of roots.
    PartParentCycle,
    // Warning: a part names a mirror that does not name it back - a null or
    // other mirror on the named part, or itself (null is the unpaired
    // state; self is no pair). A mirror resolving to no part is
    // DanglingReference's subject alone. `object` = the part, `reference` =
    // the mirror it names, `index` = its slot, `field` = mirrorIds.
    PartMirrorAsymmetric,
    // Warning: a part that is not a root names a list in its vocabularyIds
    // cell. The list is declared per root; nothing reads it per subtree,
    // and a per-subtree policy retires this code rather than flipping it. A
    // part whose parent resolves to no part is a root here as in
    // PartParentCycle, and a cell holding an id of another kind is
    // ReferenceTargetMismatch's alone. `object` = the part, `reference` =
    // the list it names, `index` = its slot, `field` = vocabularyIds.
    PartVocabularyNotOnRoot,
    // A part-members entry's `objectTypes` cell is Invalid, past the
    // extension range or Part - no table of members can be meant; `object`
    // = the entry's part, `index` = the entry, `field` = objectTypes.
    // PartMemberObjectTypeMismatch abstains on the entry.
    PartMemberObjectTypeInvalid,
    // A member of a part-members entry is of an object type other than the
    // entry's `objectTypes` cell. The id carries its type, so the member
    // need not resolve: one no loaded fragment holds reports here and,
    // where that is checked, as DanglingReference too. A null member is no
    // reference, an unresolved one of the cell's type DanglingReference's
    // subject alone, one of another asset ReferenceForeignAsset's. `object`
    // = the entry's part, `reference` = the member, `index` = the entry,
    // `subIndex` = the member's position, `field` = memberIds.
    PartMemberObjectTypeMismatch,
    // The same object is listed more than once among the entries of one
    // (part, object type) pair - within an entry or across the pair's
    // entries of one fragment.
    // `object` = the part, `reference` = the member, `index` = the entry of
    // the repeat, `subIndex` = its position, `field` = memberIds.
    PartMemberDuplicate,
    // A part-members entry whose `partIds` cell is null: its members belong
    // to no part (a removed part sweeps its entries, so only authoring
    // produces one). The entry's members are not checked. `index` = the
    // entry, `field` = partIds.
    PartMembersUnowned,
    // A part lists a split joint or an expression phase - both drive the
    // part's joints - and contains no joints: no PartMembers entry of
    // object type Joint names the part or any part under it, at any depth,
    // in any fragment of the asset. An empty Joint entry declares the
    // listing and counts; a part is checked with its whole subtree because
    // a part contains its descendants' listings. A part on a parent cycle
    // contains what any part on or under the cycle lists; the cycle is
    // PartParentCycle's. Checked per listed id of the entry's object type
    // that a fragment of the set defines, in an entry whose partIds cell
    // names a resident part: a null placeholder lists nothing, an id of
    // another kind is PartMemberObjectTypeMismatch's and a dangling one
    // DanglingReference's alone. Checked only off a whole asset: a part
    // under the lister may list the joints in a fragment outside the set.
    // `object` = the split joint or phase,
    // `reference` = the part, `index` = the entry, `subIndex` = the
    // position in memberIds, `field` = memberIds.
    PartReferenceWithoutJoints,
    // A split joint is listed by more than one part of the asset: the
    // joints it drives are those of the one part listing it, and a second
    // lister leaves them undecided. Among the part-members entries of
    // object type SplitJoint whose partIds cell names a resident part, the
    // first to list the split joint, in fragment and entry order, gives
    // its part; every listing of it by another part reports. A part
    // listing it twice is PartMemberDuplicate's, and a split joint no
    // such entry lists drives no joints (PartObjectUncovered's in a
    // fragment holding a part, while no entry of a resident part, of any
    // object type, holds its id). `object` = the entry's part,
    // `reference` = the split joint, `index` = the entry, `subIndex` = its
    // position, `field` = memberIds.
    SplitJointPartAmbiguous,
    // A part and the mirror it names both declare a side (Left, Right or
    // Center) and the two are not Left <-> Right. A pair with an undeclared
    // side, a null mirror or a mirror resolving to no part (DanglingReference's
    // subject alone) is no finding. `object` = the part, `reference` = the
    // mirror, `index` = its slot, `field` = sides.
    PartMirrorSideMismatch,
    // Warning: a part declared Left, Right or Center lists a joint whose
    // authored JointSymmetry side contradicts it - Right under Left, Left
    // under Right, either under Center; the symmetry rows are read by their
    // jointIds key. Direct Joint listings only. `object` = the part,
    // `reference` = the joint, `index` = the members entry, `subIndex` =
    // the position, `field` = sides.
    PartSideContradictsMembers,
    // Warning: a part's sides cell holds a value outside the SymmetrySide
    // enumerators (Invalid is the fresh cell and no finding). `object` =
    // the part, `index` = its slot, `field` = sides.
    PartSideInvalid,
    // A role entry whose `partIds` cell is null gives no part's member a
    // role (a removed part sweeps its entries, so only authoring produces
    // one). The entry is not checked further. `index` = the entry, `field` =
    // partIds.
    PartMemberRolesUnowned,
    // A role entry's `memberIds` cell names no member its part lists: the
    // cell is null (a removed member sweeps its entries, so only authoring
    // produces one), or no part-members entry of the part in the role
    // entry's fragment holds the id. `object` = the part, `reference` = the
    // member, `index` = the entry, `field` = memberIds.
    PartMemberRoleUnlisted,
    // A role entry's `partRoleIds` cell is null: the entry gives its member no
    // role (a removed role sweeps its entries, so only authoring produces
    // one). The entry's role is not checked further. `object` = the part,
    // `index` = the entry, `field` = partRoleIds.
    PartMemberRoleEmpty,
    // Two entries of one (part, member object type) pair give a ChainStart
    // role, or two a ChainEnd role, among the entries of one fragment. A
    // role's type is read from its own entry, so a role no loaded fragment
    // holds is of no type here; an entry holding no member is of no pair.
    // `object` = the part, `index` = the entry of the repeat, `subIndex` =
    // the entry of the first, `field` = partRoleIds.
    PartMemberRoleTypeDuplicate,
    // Warning: an endpoint of a part - a joint its role entry gives a
    // ChainStart or a ChainEnd role - is not active at a LOD at which a
    // joint the part lists is: what binds to that end of the chain - a part
    // attached under the ChainEnd joint, a follower copying the joint in
    // its role - has no joint there. A joint is active where the unit of
    // the joint table keying it places it (`dna3algo::activeAt`): the LODs
    // its chunk's set holds; a joint two units key is
    // DuplicateDefinition's and is read at the later one. The joints read
    // against the endpoint are the part's direct Joint listings in the
    // validated fragments of the asset, a listing unit off its shape
    // listing nothing, so a part all of whose joints leave at a LOD is not
    // reported there. Checked between two joints validated fragments hold,
    // whatever the scope admits of the listings and the joint tables. Not
    // checked: an entry of no part, an entry naming a member of another
    // kind or none, a joint of a unit that is not loaded, a role no loaded
    // fragment holds, and a role unit whose columns are off their shape.
    // One finding per (part, joint) over the validated fragments of the
    // asset, on the first entry in walk order (fragments, role entries)
    // that gives it such a role, and in that entry's fragment - a scope
    // refusing that entry's unit sees none: `object` = the joint,
    // `reference` = the part, `index` = the entry, `field` = memberIds,
    // `lod` = the coarsest LOD at which a joint of the part is active and
    // the endpoint is not.
    PartEndpointInactiveAtLOD,
    // Warning: a keyed object of a fragment that holds a part that no part
    // of its asset lists. Exempt are the object types that are not objects
    // of a character: Part, Composition, Vocabulary, PartType, PartRole,
    // UVSet, TextureMapType, MLGraph, DeltaGroup, GUI, MixRegionSet. A
    // listing in another fragment of the asset covers
    // it (an entry whose partIds cell names no resident part lists
    // nothing); a lister that is not resident cannot be seen, so the
    // check is made only off a whole asset, and one fragment of an
    // asset validated alone as its whole warns about what the others
    // list. A fragment without a part is not characterised and is not
    // checked. One issue per object: `object` = the object, `index` = its
    // slot, `unitId` = its chunk, `field` = its table.
    PartObjectUncovered,

    // The closure checks of a composition (ChildNotRoot, the Outside
    // codes, Cycle through parts) check RESIDENT parts - parts a validated
    // fragment holds; any other id is no finding of theirs (the columns are
    // AllowUnresolved: a member need not be loaded, and an id a loaded
    // fragment does not hold reads the same). The duplicate, follower cycle
    // and self-edge checks read the cells alone. A null child, follower or
    // provider cell names nothing: the child-side checks and the pair's
    // check of it are skipped. The closure the Outside codes check
    // against is the composition's, over the validated set; a part whose
    // parent chain ends at a part no validated fragment holds is checked
    // outside it off a whole asset of its own, and on a part of that asset
    // where the composition names no child of it - elsewhere the chain may
    // reach a child outside the set - while one whose chain ends in the
    // set, at a root or returning on itself, is checked on any set. A
    // composition whose edge or pair dependent list is absent
    // (RequiredColumnAbsent) is not checked; an absent memberLods list
    // leaves its LOD map alone unchecked.
    //
    // An attachment child is a resident part whose `parentIds` cell is not
    // null: attaching it would detach it from its authored parent. The cell
    // alone decides, whether or not the parent resolves - a parent in a
    // fragment that is not loaded is still a parent, and the verdict must
    // not change with what is resident (the part chain walks end at an
    // unresolved parent for their own reasons). `object` = the
    // composition, `reference` = the child, `index` = the slot, `subIndex`
    // = the edge, `field` = attachmentChildPartIds.
    CompositionChildNotRoot,
    // A child part appears in two edges of one composition. `object` = the
    // composition, `reference` = the child, `index` = the slot, `subIndex`
    // = the edge of the repeat, `field` = attachmentChildPartIds.
    CompositionChildDuplicate,
    // A non-null parent is a resident part outside the closure. `object` =
    // the composition, `reference` = the parent, `index` = the slot,
    // `subIndex` = the edge, `field` = attachmentParentPartIds.
    CompositionParentOutside,
    // The edge's parent reaches the edge's own child by walking authored
    // parents and, from a root, the first edge attaching it: the composed
    // hierarchy is cyclic (a part attached under itself included). Every
    // edge on the cycle reports (under one edge per child; a repeated child
    // is CompositionChildDuplicate's, and an edge whose child is no root
    // attaches nothing here - it is CompositionChildNotRoot's). `object` = the composition,
    // `reference` = the child, `index` = the slot, `subIndex` = the edge,
    // `field` = attachmentParentPartIds.
    CompositionCycle,
    // A follower / provider is a resident part outside the closure.
    // `object` = the composition, `reference` = the part, `index` = the
    // slot, `subIndex` = the pair, `field` = followerPartIds / providerPartIds.
    CompositionFollowerOutside,
    CompositionProviderOutside,
    // A pair's follower follows itself: its provider, the provider of the
    // first pair that provider follows in, and on, return to it - a pair
    // whose follower is its provider the shortest cycle. A follower copies
    // its provider's transforms, so no part of a cycle can be evaluated
    // first. Read from the cells alone; every first pair of its follower
    // on the cycle reports, and a later pair of a repeated follower, on a
    // cycle or not, is CompositionFollowerDuplicate's alone.
    // `object` = the composition, `reference` = the follower, `index` = the
    // slot, `subIndex` = the pair, `field` = providerPartIds.
    CompositionFollowerCycle,
    // A follower part appears in two pairs of one composition (one writer
    // per destination). `object` = the composition, `reference` = the
    // follower, `index` = the slot, `subIndex` = the pair of the repeat,
    // `field` = followerPartIds.
    CompositionFollowerDuplicate,
    // Warning: two resident children of one composition follow lists of
    // different identity: the (names, versions) pairs of the entries their
    // vocabularyIds cells name differ. Ids of two assets are never
    // compared. The first child in edge order whose list is loaded sets
    // the identity and every later child whose loaded list carries another
    // reports; a child naming no list, or one that is not loaded, is not
    // checked. `object` = the composition, `reference` = the child, `index`
    // = the slot, `subIndex` = its edge, `field` = attachmentChildPartIds.
    CompositionVocabularyMismatch,
    // A pair's `correspondenceModes` cell is Invalid (unauthored) or outside
    // the enum: the pair names no pairing rule. Read from the cell alone,
    // whatever the parts carry (a cell missing from the inner list is the
    // structural gate's or RequiredColumnAbsent's). `object` = the
    // composition, `index` = the slot, `subIndex` = the pair, `field` =
    // correspondenceModes.
    CompositionCorrespondenceInvalid,
    // The LOD correspondence of a composition does not pair the axes: a
    // memberAssetIds cell repeats an asset or lists one that is no member
    // asset - one a non-null cell of the composition's edges and pairs
    // names (`field` = memberAssetIds, `subIndex` = the cell's position),
    // a non-empty memberLods entry is not the composing asset's declared
    // numLODs long (`field` = memberLods, `subIndex` = the asset's
    // position, `measure` = the entry's length), a cell is not below the
    // member asset's declared numLODs (`field` = memberLods, `subIndex` =
    // the asset's position, `lod` = the cell's position k, `measure` = the
    // cell), or a cell is below the cell before it (the same fields); an
    // equal neighbour is no finding, and a cell failing both clauses
    // reports once. An asset's numLODs is the one its first validated
    // fragment declaring one declares: an entry's length is abstained from
    // while no fragment of the composing asset declares, its cells' bound
    // while none of the member asset does. An empty entry is the identity,
    // no finding. A member asset is of the composing fragment's database,
    // as the composing asset is: a cell of another database names none and
    // a fragment of another database is a fragment of neither, so a set
    // moved by dna3::Fragment::remap onto another database lists no member
    // until the cells naming its other fragments are rewritten onto it.
    // `object` = the composition, `index` = the slot.
    CompositionLodMapInvalid,
    // Warning: a member asset of a composition declares another numLODs
    // than the composing asset and no memberAssetIds cell lists it. A
    // listed asset's empty memberLods entry states the identity and is no
    // finding. Checked once a validated fragment of each of the two assets
    // declares a numLODs, and not while the memberLods column is absent
    // beside its anchor (RequiredColumnAbsent's). `object` = the
    // composition, `index` = the slot, `field` = memberLods, `measure` =
    // the member's declared numLODs; stamped with the member's first
    // declaring fragment, one finding per member asset in frame order.
    CompositionLodMapDefaulted,

    // Reported by the Remove pass, never by validate: the selection removes
    // an owner (`object`) whose keyed owned record (`reference`) the chain
    // excluded (Selection::exclude); `assetId` / `fragmentId` name the
    // owner's fragment.
    OwnedRecordExcluded,

    // Reported by a pass, never by validate: its edit reaches a fragment
    // whose backing is not Mutable (`assetId` / `fragmentId`); `object` =
    // the object whose entry of that fragment the edit writes (null: an
    // entry of no object, or the fragment as a whole), `reference` = the
    // selected object it follows from (null: none).
    EditReachesImmutableBacking,

    // Warning, reported by the Remove pass, never by validate: the removal
    // cuts the dependencyOperationIds entry that held a Gather (`object`)
    // behind the ControlScatter of its unit (`reference`) writing an ML
    // control it reads; the scatter still writes it, and the Gather, now
    // ordered by its unit's lists alone, may be evaluated ahead of the
    // write and read the control as reset. `assetId` / `fragmentId` name
    // the Gather's fragment; one finding per Gather.
    MLGatherAheadOfWriter,

    // The record codes check a content unit's entries against each other,
    // against their enum and, for a keyed region, against its owner cell;
    // a null cell in a mapping record that is not its entry's owner cell is
    // "no reference" to them as to every check (a converter keeps a legacy
    // row whose index resolved to nothing), a null OwnerRef cell on a
    // region is a region without its owner. `index` = the entry (a keyed
    // unit: the slot).
    //
    // One transfer maps the same target joint twice; `object` = the
    // transfer's mesh, `reference` = the joint, `subIndex` = the second
    // mapping.
    SkinTransferMappingDuplicate,
    // Two animated maps of one fragment bind the same (texture map, mask)
    // pair - both cells set; a half-bound map is BindingIncomplete's. Every
    // later map in walk order (units by ascending id, slots) binding the
    // first map's pair reports: `object` = the reporting map, `reference` =
    // the first map, `field` = animatedMaps.textureMapIds, `unitId` / `index`
    // = the reporting map's unit and slot, `subIndex` = the first map's
    // unit.
    AnimatedMapChannelDuplicate,
    // One animatedMapMappings unit holds two rows of one (controlId,
    // animatedMapId) pair over one [fromValue, toValue] interval, the
    // endpoints compared as the evaluator compares them (by value, so a
    // signed zero is zero; a NaN by its bits): a map's band is one row per
    // input interval of each driving control, and the evaluator takes the
    // first row whose interval holds the input, so the second never
    // writes; rows of the pair over distinct intervals are the band. `object` = the map,
    // `reference` = the control, `field` =
    // animatedMapMappings.animatedMapId, `unitId` / `index` = the unit and
    // the later row's slot, `subIndex` = the first row's slot. A null cell
    // is no reference; the map's rows in a second unit are
    // AnimatedMapOutputDuplicate's.
    AnimatedMapActivationDuplicate,
    // A deformation's deformationType is outside JointsOnly ..
    // JointsAndBlendShapes (Invalid included); `object` = the phase,
    // `reference` = the mesh.
    ExpressionPhaseMeshDeformationTypeInvalid,
    // One chunk holds the same (phase, mesh) deformation twice; `object` =
    // the phase, `reference` = the mesh, `index` = the second entry.
    ExpressionPhaseMeshDeformationDuplicate,
    // One chunk holds the same (mesh, channel) mapping twice; `object` =
    // the mesh, `reference` = the channel, `index` = the second entry.
    MeshBlendShapeChannelMappingDuplicate,
    // A target names a channel no mapping entry of its asset pairs with its
    // mesh, checked only off a whole asset and where a loaded fragment of
    // that asset holds a mapping entry (a target whose asset carries no
    // mapping tier is not checked); `object` = the mesh, `reference` = the
    // channel, `index` = the target entry, `subIndex` = the target.
    BlendShapeTargetChannelUnmapped,
    // A mesh region's meshIds cell is null - every region belongs to one
    // mesh; `object` = the region, `field` = meshIds.
    MeshRegionWithoutMesh,
    // A mesh region's split map holds no mask on the region's mesh in the
    // region's chunk, so the region reaches no vertex. Checked only off a
    // whole asset, where a loaded fragment of the region's asset holds a
    // mask entry in that chunk (regions load without their masks: a chunk
    // holding no mask entry is not checked). A cell
    // resolving to no split map or no mesh of the asset is the reference
    // checks'. `object` = the region, `reference` = the split map, `field`
    // = splitMapIds.
    MeshRegionMaskAbsent,
    // A mix region's mixRegionSetIds cell is null - every region belongs to one
    // set; `object` = the region, `field` = mixRegionSetIds.
    MixRegionWithoutSet,
    // Warning: no resident mix region of the fragment, at any LOD, names
    // the set, so a load leaving out the only unit whose region names a
    // set warns about that set; `object` = the set.
    MixRegionSetUnused,

    // An external object's `keys` cell is empty: an external identity
    // without a key names nothing. `object` = the entry, `index` = its
    // slot, `field` = keys.
    ExternalObjectKeyEmpty,
    // Two live entries of one fragment's external-object table carry the
    // same (types, keys) pair: one external datum identified twice. Checked
    // within the fragment (the table is its singleton), never across the
    // set, and never against the external side. `object` = the repeat,
    // `reference` = the first, `index` = the repeat's slot, `subIndex` =
    // the first's, `field` = keys.
    ExternalObjectKeyDuplicate,

    // A part-type list's `names` cell is empty: the name is half of the
    // list's identity. `object` = the list, `index` = its slot, `field` =
    // names.
    VocabularyNameEmpty,
    // Two live lists of one asset carry the same (names, versions) pair:
    // two copies under one identity, whatever their content. Checked across
    // the asset's loaded fragments.
    // `object` = the repeat, `reference` = the first, `index` = the
    // repeat's slot, `subIndex` = the first's, `field` = names.
    VocabularyDuplicate,
    // A part type's vocabularyIds cell is null - every type belongs to one
    // list; `object` = the type, `index` = its slot, `field` =
    // vocabularyIds.
    PartTypeWithoutVocabulary,
    // A part type's `names` cell is empty: a type without a word. `object`
    // = the type, `index` = its slot, `field` = names.
    PartTypeNameEmpty,
    // Two live types naming one list carry the same word, checked across
    // the asset's loaded fragments; a type naming no list is
    // PartTypeWithoutVocabulary's alone, and one whose cell holds an id of
    // another kind ReferenceTargetMismatch's. `object` = the repeat,
    // `reference` = the first, `index` = the repeat's slot, `subIndex` =
    // the first's, `field` = names.
    PartTypeNameDuplicate,
    // A part is typed by a type of another list than the one its root
    // names. Checked where the type is loaded and names a list and the root
    // names one: the two ids are compared, so neither list need be loaded.
    // Not checked where no root can be read - a part on or under a parent
    // cycle, or one whose chain ends at a parent no loaded fragment holds -
    // nor where either list cell holds an id of another kind
    // (ReferenceTargetMismatch's alone). `object` = the part, `reference`
    // = the type, `index` = the part's slot, `field` = partTypeIds.
    PartTypeOutsideVocabulary,
    // Warning: a typed part - its partTypeIds cell holds a PartType id,
    // resolved or not - sits under a root whose vocabularyIds cell is
    // null, the root itself included. Not checked where no root can be
    // read. `object` = the part, `reference` = its root, `index` = the
    // part's slot, `field` = partTypeIds.
    PartVocabularyUndeclared,
    // A role's vocabularyIds cell is null - every role belongs to one
    // list; `object` = the role, `index` = its slot, `field` =
    // vocabularyIds.
    PartRoleWithoutVocabulary,
    // A role's `names` cell is empty: a role without a word. `object` = the
    // role, `index` = its slot, `field` = names.
    PartRoleNameEmpty,
    // Two live roles naming one list carry the same word, checked across
    // the asset's loaded fragments; a role naming no list is
    // PartRoleWithoutVocabulary's alone, and one whose cell holds an id of
    // another kind ReferenceTargetMismatch's. `object` = the repeat,
    // `reference` = the first, `index` = the repeat's slot, `subIndex` =
    // the first's, `field` = names.
    PartRoleNameDuplicate,
    // A role's `types` cell holds Invalid - the fresh cell - or a value
    // outside the PartRoleType enumerators: a stored role states its type.
    // `object` = the role, `index` = its slot, `field` = types.
    PartRoleTypeInvalid,
    // Two live roles naming one list are both ChainStart roles, or both
    // ChainEnd roles, checked across the asset's loaded fragments: a list
    // holds at most one role of each chain type. Plain roles repeat, a
    // type that is none of the three is PartRoleTypeInvalid's alone, and a
    // role naming no list is of no list here. `object` = the repeat,
    // `reference` = the first, `index` = the repeat's slot, `subIndex` =
    // the first's, `field` = types.
    PartRoleTypeDuplicate,
    // A role entry gives a role of another list than the one its part's
    // root names. Checked where the role is loaded and names a list and the
    // root names one: the two ids are compared, so neither list need be
    // loaded. Not checked where no root can be read, nor where either list
    // cell holds an id of another object type (ReferenceTargetMismatch's
    // alone); a role no loaded fragment holds is DanglingReference's.
    // `object` = the entry's part, `reference` = the role, `index` = the
    // entry, `field` = partRoleIds.
    PartMemberRoleOutsideVocabulary,
    // A part type's `requirements` cell, or an element of its
    // `allowedSides` list, holds a value outside its enumerators. Invalid
    // is an enumerator and no finding: the undeclared requirement, and in
    // the list an element naming no side. One finding per requirements
    // cell and per allowedSides element; `object` = the type, `index` =
    // its slot, `subIndex` = the position in allowedSides (0 for
    // requirements), `field` = the column.
    PartTypeConfigInvalid,
    // An entry of one list names an entry of another: an element of a part
    // type's `allowedParentIds` names a type of another list than the
    // type's own. Checked where the named type is loaded and both types
    // name a list: the two ids are compared, so neither list need be
    // loaded. A null element is data, and one holding an id of another
    // kind is ReferenceTargetMismatch's alone. `object` = the type,
    // `reference` = the type it names, `index` = the type's slot,
    // `subIndex` = the position, `field` = allowedParentIds.
    VocabularyEntryOutside,
    // A part type's vocabularyIds cell names a list of another fragment of
    // its asset. The cell's stamp is compared with the fragment that
    // stores the type, so the list need not be loaded and the type's own
    // id is not trusted for it; a cell of another kind is
    // ReferenceTargetMismatch's alone and one of another asset
    // ReferenceForeignAsset's. `object` = the type, `reference` = the
    // list, `index` = the type's slot, `field` = vocabularyIds.
    PartTypeOutsideVocabularyFragment,
    // A role's vocabularyIds cell names a list of another fragment of its
    // asset, checked as a part type's cell is. `object` = the role,
    // `reference` = the list, `index` = the role's slot, `field` =
    // vocabularyIds.
    PartRoleOutsideVocabularyFragment,
    // A part's listing or role entry is stored in another fragment of its
    // asset than the one its partIds cell names: the entries of
    // PartMembersUnit and PartMemberRolesUnit are read from the fragment
    // the part's id names. The cell's stamp is compared with the fragment
    // that stores the entry, so the part need not be loaded; a null cell
    // is PartMembersUnowned's or PartMemberRolesUnowned's, a cell of
    // another kind or of another asset the reference codes' alone, and
    // the entries of a unit RequiredColumnAbsent reports are not checked.
    // `object` = the part, `unit` / `field` = the entry's unit and partIds,
    // `index` = the entry.
    PartEntryOutsidePartFragment,

    // The structural gate
    // (dna3::Fragment::validate(Structural)) failed on a
    // fragment of the validated set: unit interiors are not safe to read, so
    // its semantic checks were SKIPPED. `object` is empty; `unitId` = 0. The
    // gate holds every keyed table's declared parallel columns to the key's
    // length, so no code here checks them; a declared group's dependent it
    // admits absent is checked by its Required tag.
    StructuralInvalid,
    // A unit of a type the base schema or an attached extension declares
    // is stored at a unit version none of them declares: no read types it,
    // so no check reads its content and a reference into it resolves to
    // nothing. One finding per unit, ahead of every check's findings on its
    // asset and in no call the scope refuses: `unit` = the type's label,
    // an extension's included, `unitId` = the unit's id, `index` = the stored
    // unit version, `subIndex` = the unit's type; `object` is empty. A unit
    // of a type none of them declares is not checked.
    UnitVersionUndeclared,
    // A unit whose entry carries n2io::flags::Derived lies at a unit id no
    // unit of its fragment without the flag holds: its eviction, which every
    // verb changing identity runs, would move the fragment's unitIdSpan. One finding per
    // unit: `unit` = its label where a walked schema declares it, else
    // null, `unitId` = its id, `subIndex` = its type; `object` is empty.
    DerivedUnitIdUnheld,

    // An RBF solver's rbfPoseIds row lists more than kMaxNumRBFSolverPoses
    // poses, null cells included, whatever its rows hold. Checked in a
    // chunk stating some LOD. `object` = the solver, `index` = its slot,
    // `field` = rbfPoseIds, `subIndex` = the number listed, `measure` = the
    // ceiling.
    NumRBFSolverPoses,
    // The constraint entries of one chunk stating some LOD, both tables and
    // every slot, keyed or not, compose through more than
    // kMaxNumConstraintPathSteps path steps: a step is one joint of a
    // target's path, or of the up object's path under Object or
    // ObjectRotation, into the parent frame of the entry's constrained
    // joint - the joints EvaluationDependencyCycle names as read, a root
    // constrained joint's included. A path whose joint or frame reaches no
    // root is no step. The chunk's walk ends at the step past the ceiling,
    // whichever kinds are selected: its later steps are read for no code,
    // EvaluationDependencyCycle's edges included: a cycle closing through a
    // joint read behind the stop is not reported. One finding per chunk:
    // `unitId` = the chunk, `field` = targetJointIds, `subIndex` = the
    // steps counted, the ceiling plus one, `measure` = the ceiling.
    NumConstraintPathSteps,

    // Warning: a finite value of a delta block's `deltas` or of a network
    // layer's `weights` or `biases` has a magnitude of kHalfFloatInfinityFrom
    // or more: an evaluator holding these columns as 16-bit floats holds it
    // as infinity. The data is well-formed and exact in 32-bit storage.
    // First offender per column per entry, addressed as NonFiniteValue's;
    // `field` names the column, `measure` carries the value. Not checked
    // past a column's first non-finite value (NonFiniteValue's).
    ValueBeyondHalfFloat,
    // The walk over a fragment's roles by position steps more than
    // kMaxNumPSDStepsByPosition offsets: for each definition holding an id,
    // every offset j >= 1 past its stated target and corrective along the
    // first expression list of two phases or more holding each, whether
    // the phase there takes a role or not. Counted without the walk where a
    // check first reads the roles by position: past the ceiling, no role by
    // position of the fragment is read, so PSDDefinitionFunctionType and
    // PSDControlDefinitionAgreement go unreported on such roles and, while
    // any fragment of the set is past it, ExpressionOrphan and
    // PSDNestingCycle are not checked.
    // Reported after the selected checks, once per fragment, under every
    // selection whose checks read the roles by position (Shapes, Coverage,
    // Graphs) and every scope: `field` = targetExpressionPhaseIds,
    // `subIndex` = the steps counted, `measure` = the ceiling.
    NumPSDStepsByPosition,
    // Warning: a keyed table's slot holds an id of another identity space -
    // another fragment's, asset's or database's. No keyed lookup reaches
    // its entry: n2io::Buffer::slot, the analyses' keyed reads and the
    // checks that read through them (the PSD roles among them) skip it.
    // The data is well-formed. One finding per slot:
    // `field` names the table, `index` the slot, `object` the id,
    // `subIndex` its ordinal; `reference` is null.
    KeyOutsideTableSpace,
    // A PSD definition states as its corrective (correctiveExpressionPhaseIds)
    // a phase an earlier triplet holds as corrective, the stated triplets
    // of each fragment ahead of its triplets by position, fragments in
    // order: another definition's stated one, or across fragments one by
    // position. A corrective is the difference of one triplet. One finding
    // per such definition: `object` = the definition, `reference` = the
    // phase, `index` = its slot, `subIndex` = the earlier triplet's
    // definition slot in its fragment, `field` = correctiveExpressionPhaseIds.
    PSDCorrectiveDuplicate,
    // The PSD triplets admit no nesting layer: a complex phase is below
    // itself, a triplet being below another where the other's complex
    // phase lists its corrective among its inputs, an input read through
    // its Split source chain, or where its complex phase's base inputs are
    // a strict subset of the other's (the base inputs, at least two, as
    // PSDDefinitionIdTableUnit states them), over the asset's fragments.
    // ExpressionGraphCycle is the inputPhaseIds graph's alone: a corrective
    // need not combine its complex phase, nor is containment an input.
    // Checked only off a whole asset: a corrective another fragment's
    // definition states would read as a base input.
    // `object` / `reference` carry the back-edge between two complex
    // phases that list a corrective, `field` = complexExpressionPhaseIds.
    PSDNestingCycle,
    // A GUI-to-raw or animated map mapping's band runs backwards: its
    // fromValue, finite, past its finite toValue. A band runs from
    // fromValue to toValue; a band of one value (fromValue equal to
    // toValue) holds that input alone and is well-formed; a band with a
    // non-finite end is NonFiniteValue's alone. A backwards band holds no
    // input: GUIToRawBandOverlap and GUIToRawRunSplit find nothing of it or
    // against it, and it stays an entry of its run. Checked on
    // the walk over the stored floats and addressed as NonFiniteValue's
    // finding on the record: `unit` = guiToRawMappings or
    // animatedMapMappings, `field` = fromValue, `measure` = the fromValue.
    MappingBandReversed,
    // Warning: an RBF solver holding rows and poses states no deltas, so no
    // driver value: a definition of the solver (what an RDF file holds),
    // valid, which an evaluator does not evaluate. `field` deltas, `object`
    // = the solver, `index` = solver.
    RBFSolverWithoutDeltas,
    // A pair's follower is the attachment child of an edge whose parent is
    // the pair's provider, or a part under that child by authored parents:
    // the follower's joints hang under the provider's endpoint and copy the
    // provider's transforms, so its motion reaches them twice. Checked
    // against the edge's parent part alone, the cells of the composition's
    // database alone, on a follower a validated fragment holds, whose
    // authored parents are walked over the parts validated fragments
    // hold. `object` = the composition, `reference` = the
    // follower, `index` = the slot, `subIndex` = the pair, `field` =
    // followerPartIds.
    CompositionDoubleTransform,
    // An edge's parent part names no endpoint for its child to hang under:
    // no role entry of the part's fragment gives a joint of it a ChainEnd
    // role and its direct Joint listing in that fragment holds no non-null
    // joint or more than one. Two ChainEnd entries are
    // PartMemberRoleTypeDuplicate's. Checked on a parent a validated
    // fragment holds and a non-null child, the cells of the composition's
    // database; not checked while an entry of the part names a role no
    // validated fragment holds (it may be a ChainEnd). `object` = the
    // composition, `reference` = the parent, `index` = the slot,
    // `subIndex` = the edge, `field` = attachmentParentPartIds.
    CompositionEndpointUndecided,
    // A pair's parts do not correspond under its correspondenceModes cell
    // (the rule CorrespondenceMode states): Positional with direct Joint
    // listings of two lengths (placeholders counted); Role with a Plain
    // role given twice within one side, a side giving no Plain role or one
    // the other side does not match; or a follower joint copying a second
    // provider joint, through this pair or an earlier one. A pair is
    // checked whose two parts validated fragments hold, of the
    // composition's database, its mode Positional or Role, its follower
    // in no earlier pair (CompositionFollowerDuplicate's); under Role the
    // clauses past the repeat are not checked while a role entry of either
    // part names a role no validated fragment holds. `object` = the
    // composition, `reference` = the follower, `index` = the slot,
    // `subIndex` = the pair, `field` = followerPartIds.
    CompositionFollowerCorrespondence,
    // Two entries of one auxiliary kind name one mesh: a mesh holds at most
    // one geometry entry, one skin entry (none: a mesh without skin
    // weights) and one blend shape target entry (its every target), over
    // every unit of every validated fragment. Every
    // later entry in walk order (fragments, units by ascending id, slots)
    // reports: `object` = the mesh, `unit` / `field` = the entry's unit and
    // meshId, `unitId` / `index` = its unit and slot. A null meshId is
    // RequiredReferenceNull's; a skin entry holding no vertex skins nothing
    // and is not counted (beside the mesh's skin it is
    // SkinWeightColumnLength's wherever the mesh has vertices).
    AuxiliaryEntryDuplicate,
    // An RBF solver's rbfPoseIds row lists one pose twice: the solver would
    // weigh the pose's target twice. Every later position reports:
    // `object` = the solver, `reference` = the pose, `field` = rbfPoseIds,
    // `index` = the solver's slot, `subIndex` = the position. A null cell
    // is no reference.
    RBFSolverPoseDuplicate,
    // A delta block holding a row names a group another fragment of its
    // asset assigned: a group's blocks are stored in the fragment that
    // assigned the group, also where another fragment holds the group in
    // its delta group table. The cell's stamp is compared with the
    // fragment that stores the block, so the group need not be loaded; a
    // block holding no row carries nothing and is not checked, a null cell
    // is no reference, a cell of another kind or of another asset the
    // reference codes' alone. `object` = the group, `unitId` / `index` =
    // the block's unit and slot, `field` = deltaGroupId.
    DeltaBlockOutsideGroupFragment,
    // The descriptor declares LODs and no chunk of `lodSpans` states one -
    // none stated, or each {1, 0}; any other span, reversed or past
    // numLODs, is LODSetInvalid's or LODSetBeyondDeclared's - and the
    // fragment holds no populated Partitioned unit past `lodSpans` (each
    // such unit is LODChunkBeyondDeclared's): nothing places any of its data
    // at a LOD it declares. One issue a fragment: `unit` = descriptor, `field` =
    // lodSpans, `index` = numLODs.
    LODSetAbsent,
    // The chunks an ML operation of which writes a control a Gather reads
    // search their scatters' closures - the strongly connected sets of ML
    // operations their lists reach - for a control the same chunk writes
    // through more than kMaxNumMLChunkClosureReads cells: per such chunk,
    // each Gather input and each list entry, whatever it names, of each set
    // its scatters' closures reach, a set once, summed over such chunks of
    // every frame stating some LOD in frame and chunk order. Counted ahead
    // of the graph's relays for those chunks: past the ceiling a scatter of
    // such a chunk whose closure reaches a control its chunk writes, or
    // whose search the ceiling stopped, reads nothing through its closure,
    // and a cycle through such a read is not reported. One finding a
    // validate, after EvaluationDependencyCycle's: `unitId` = the chunk
    // whose count passed the ceiling, `field` = inputControlIds, `subIndex`
    // = the cells counted, the ceiling plus one, `measure` = the ceiling.
    NumMLChunkClosureReads,
    // The ML operations the lists of the scatters of the frames validated
    // reach, or the list entries naming one of them, number 2^32 - 2 or
    // more, past the 32 bits EvaluationDependencyCycle's graph numbers them
    // in: no scatter reads through its closure, and a cycle through such a
    // read is not reported. One finding a validate, after
    // EvaluationDependencyCycle's: no fragment identity and `unitId` 0, as
    // the operations span frames, `field` = dependencyOperationIds.
    NumMLScatterReach,

    Count,  // sentinel - keep last
};

enum class Severity : std::uint8_t {
    // The data breaks a library invariant; consumers may misbehave on it.
    Error,
    // Convention breach; the data remains evaluable.
    Warning,
};

// One finding. Addressing is code-specific: `assetId` / `fragmentId` name
// the fragment the finding was located in (an asset-wide finding - a
// NumJointHierarchyRoots - its asset's first validated fragment, an
// agreement finding - a DescriptorMismatch - the disagreeing fragment),
// `lod` is a LOD where the code's comment states one and 0 otherwise,
// `unitId` is the id of the owning unit, `unit` names the owning unit (its
// schema label, static storage) where the code sets it and is null
// otherwise, `field` names
// the offending column (string literal
// with static storage; may be null when the code implies it), `object` /
// `reference` carry the offending / referenced ids when the check resolves
// them (default PersistentId otherwise), `index` / `subIndex` locate the
// datum inside its store.
struct Issue {
    IssueCode code;
    Severity severity;
    n2io::AssetId assetId;
    n2io::FragmentId fragmentId;
    std::uint32_t lod;
    const char* unit;
    n2io::UnitId unitId;
    const char* field;
    n2io::PersistentId object;
    n2io::PersistentId reference;
    n2io::LengthType index;
    n2io::LengthType subIndex;
    // Code-specific scalar payload: the offending value for the range and
    // non-finite checks, the offending cell or entry length for
    // CompositionLodMapInvalid's memberLods findings, the member's
    // declared numLODs for CompositionLodMapDefaulted, the first block's
    // unit for DeltaGroupComponentRowsSplit, the control's unit for
    // GUIToRawMappingUnitMismatch, the Gather's chunk for
    // MLOperationControlCycle, the ceiling for NumRBFSolverPoses, NumConstraintPathSteps,
    // NumPSDStepsByPosition and NumMLChunkClosureReads; 0 otherwise.
    float measure;
};

// Receives the findings of validate() and a pass's refusal detail (the
// IssueType::Refusal codes, GUIToRawRunSplit), each valid for the report
// alone. Return false to stop the walk. Editing the subject or evicting a
// unit of it from a report, or from a ValidationScope's question, is a
// defect: the run reads the bytes it resolved at its start.
class DNA3ALGO_API_TYPE IssueSink {
public:
    DNA3ALGO_API_MEMBER virtual ~IssueSink();

    virtual bool report(const Issue& issue) = 0;
};

// Enumerator spelling of an IssueCode.
DNA3ALGO_API const char* issueCodeName(IssueCode code);

// Keeps every issue (never stops the walk) and tallies the severities.
// `field` pointers in the kept issues are string literals - stable.
class DNA3ALGO_API_TYPE CollectingIssueSink : public IssueSink {
public:
    DNA3ALGO_API_MEMBER explicit CollectingIssueSink(dna3::MemoryResource* memRes = nullptr);
    DNA3ALGO_API_MEMBER ~CollectingIssueSink() override;
    CollectingIssueSink(const CollectingIssueSink&) = delete;
    CollectingIssueSink& operator=(const CollectingIssueSink&) = delete;

    DNA3ALGO_API_MEMBER bool report(const Issue& issue) override;

    DNA3ALGO_API_MEMBER av::ConstArrayView<Issue> issues() const;
    DNA3ALGO_API_MEMBER std::uint32_t numErrors() const;
    DNA3ALGO_API_MEMBER std::uint32_t numWarnings() const;
    DNA3ALGO_API_MEMBER void clear();

private:
    struct Impl;
    dna3::ScopedPtr<Impl, dna3::PolyAllocatorDestroy<Impl>> pImpl;
};

// The kind of invariant a code checks - WHAT validate checks, the
// ValidationConfig's axis; WHICH data it reads is the ValidationScope's,
// so no kind is named after a unit or object type. Every IssueCode
// reports through exactly one (issueType); the last two are the kinds no
// boolean selects.
enum class IssueType : std::uint8_t {
    // A stored reference's target: missing, of another kind than the
    // column declares, of another asset than the referrer, null where one
    // is required, or outside the domain the column allows (a
    // composition's closure, a part's listing, the entries of the
    // referrer's own list).
    References,
    // Object identity: a PersistentId defined once across the set, a name
    // once per kind within an asset, an animated map's (texture map, mask)
    // binding once per fragment, the slot maps and ordinal counters
    // agreeing with the ids they index, a keyed table's ids of its own
    // identity space (a Warning). Fragment identity: one fragment of a
    // DNA per (assetId, fragmentId).
    Identity,
    // Declared shapes: required columns present, parallel columns and
    // pools of one length, pools packed under their spans, rows and lists
    // of the length their shape declares, one rotation representation per
    // record, a joint's delta rows of one component in one block, a
    // solver's poses and a chunk's constraint path steps within their
    // ceilings, a composition pair's parts corresponding under its mode.
    Shapes,
    // Stored values inside their domain: finite, in range, a mapping's
    // band running forward, unit quaternions, enumerators and tags the
    // schema names, indices inside
    // the pool they address, a declared binding's cells set or null
    // together.
    Values,
    // One listing per key within an entry's own rows or lists, among one
    // unit's records or among an asset's lists and each list's words, and
    // one band of a GUI-to-raw pair adding at an input.
    Uniqueness,
    // Parent chains: every joint reaches a root, every part forest and
    // composed hierarchy is acyclic, an attached child is a root under a
    // parent naming one endpoint.
    Hierarchy,
    // Dependency graphs: acyclic (a composition's followings included),
    // every edge within one graph and feeding
    // a consumer of the kind it reads, the roles the PSD structure
    // requires of its expressions, controls and definitions (a corrective
    // stated by one definition, a nesting with a layer), no twist,
    // swing or PSD net reading what another of them writes, no ML control
    // read on a cycle of ML operations across chunks.
    Graphs,
    // One writer per written object: within a fragment across its units,
    // across the fragments of an asset, and a composition's provider
    // moving a follower joint once.
    Writers,
    // The LOD axis: entries
    // within the stated chunks, a CoActive reference active wherever its
    // referrer is, an entry active no further than a reference
    // needs it, an auxiliary entry in its owner's unit, a GUI-to-raw
    // mapping entry in its controls' unit, a part's endpoints active
    // wherever a joint of the part is, a composition's LOD map pairing the
    // axes.
    LODClosure,
    // Accounting: an object the data must list, drive or write into that
    // nothing does, or that more than one does - a part's members, owned
    // phases, raw controls, UV pools, mix-region sets, an ML operation's
    // configuration row, a target's (mesh, channel) pair.
    Coverage,
    // Mirror relations: an involution whose sides agree, over joints, mesh
    // vertices and parts.
    Symmetry,
    // The conventions readers resolve data against: the descriptor's
    // coordinate system, translation measure and rotation convention
    // readable and agreeing within an asset and among a composition's
    // members, a scatter op's convention authored, a list declared on the
    // root of the parts typed against it, and on roots alone, one list
    // followed by a composition's children.
    Conventions,
    // What no kind's check reads: StructuralInvalid, the gate ahead of
    // every kind, UnitVersionUndeclared, DerivedUnitIdUnheld and
    // NumPSDStepsByPosition, the ceiling of the kinds reading the roles by
    // position. Never opt-out.
    Structural,
    // OwnedRecordExcluded, EditReachesImmutableBacking,
    // MLGatherAheadOfWriter: a pass's, never validate's.
    Refusal,
    Count,  // sentinel - keep last
};

// What a code's check covers, the fact a ValidationScope's narrowing keys
// off: a keyed entry or an auxiliary row - not checked under a scope
// refusing its unit or its object; one unit's own invariant - not checked
// under a scope refusing the unit; or the whole fragment or set - run
// whole under any scope, every unit read, of its findings only one naming
// a refused object dropped. issueExtent names each code's.
enum class ValidationExtent : std::uint8_t {
    Entry,
    Unit,
    Whole,
};

// Selects WHAT validate checks - the kinds, one boolean per IssueType in
// its order, false skipping every check of the kind whatever data it
// would read (WHICH data is the ValidationScope's axis, never a
// boolean's) - and how references that leave the validated set are
// checked. Default-constructed = every kind, strict. Severity filtering
// stays sink-side.
struct DNA3ALGO_API_TYPE ValidationConfig {
    // The caller's word on whether the validated set is its asset whole -
    // nothing stored enumerates an asset's fragments, so one never handed
    // in is known no other way - and with it the policy for an unresolved
    // reference stamped with the referrer's asset (a reference into another
    // asset is ReferenceForeignAsset's under either):
    //   Report - the set is the asset whole: dangling. Right for a
    //            self-contained fragment or a whole DNA (the default).
    //   Ignore - the set is a part of its asset, a filtered load's
    //            included: assumed to resolve elsewhere. Right for one
    //            fragment of a multi-fragment asset validated in
    //            isolation; its references are validated strictly only
    //            at the DNA level.
    // A set is a part of its asset under Report too beside a fragment of
    // that asset the structural gate refuses (StructuralInvalid). On a part
    // no check of a whole asset is made: what a code checks "only off
    // a whole asset" is what no fragment of the asset holds, and a
    // fragment outside the set may hold it.
    enum ForeignReferences : std::uint8_t {
        Report,
        Ignore,
    };
    ForeignReferences foreignReferences = Report;

    bool references = true;
    bool identity = true;
    bool shapes = true;
    bool values = true;
    bool uniqueness = true;
    bool hierarchy = true;
    bool graphs = true;
    bool writers = true;
    bool lodClosure = true;
    bool coverage = true;
    bool symmetry = true;
    bool conventions = true;

    // Whether `kind`'s boolean is set; Structural and Refusal always are.
    DNA3ALGO_API_MEMBER bool selects(IssueType kind) const;
};

// The one kind `code` reports through; IssueType::Count for a number no
// code holds.
DNA3ALGO_API IssueType issueType(IssueCode code);

// What `code`'s check covers.
DNA3ALGO_API ValidationExtent issueExtent(IssueCode code);

// Enumerator spelling of an IssueType.
DNA3ALGO_API const char* issueTypeName(IssueType kind);

// Narrows WHERE validate looks - never WHAT it checks (the config's
// kinds) nor a finding's severity (the sink's). Units through the
// ImageFilter half, the idiom fetch, evict and insert take: no entry of a
// unit the scope refuses is checked by an entry-checked or unit-invariant
// check (the censuses those checks consult still read it; a check
// over two entries - an ML operation and its configuration row - is gated
// by the operation's unit and stamped with the row's). Objects through
// isObjectNeeded: consulted per keyed entry and per auxiliary row (through
// the owner anchor - a joint's symmetry row, visual metadata and delta
// rows go with the joint, an ML operation's configuration row with the
// operation) before the entry is checked, and by the one
// funnel every finding passes - a finding naming an object the scope
// refuses is dropped. A finding of TwistSwingOutputDuplicate,
// MLScatterOutputDuplicate, DuplicateName or AnimatedMapChannelDuplicate
// names the two entries its defect stands between, `object` and
// `reference`, and is reported to every scope admitting either: two
// disjoint scopes naming one each report it once each. A part's entry checked for the object it names
// (PartReferenceWithoutJoints, PartEndpointInactiveAtLOD) is not asked
// for through its part: the funnel alone admits it, with that object. The null id names the OWNERLESS entries (a keyless
// record's cells, a null key slot, an anchor cell itself - but for
// AuxiliaryEntryOutsideOwnerUnit and PartEntryOutsidePartFragment, which
// name the owner) and every
// finding that names no object follows its verdict: a scope admits them
// by answering true for PersistentId{}; a Whole-extent code's finding
// naming no object passes whatever that verdict. enumerateObjects: a
// scope that can list its objects hands
// each to `sink` and answers Ok, and the entry-checked checks then reach
// them by keyed lookup and skip the units holding none (the reference
// walk reads every unit when one of them is ObjectActiveBeyondUse's to
// check), asking the scope per checked column rather than per entry
// (an auxiliary row, and an entry whose check also feeds a census or
// names a target, is still asked for) - the path a scope implemented in a
// slow host wants; a scope listing more than 64 objects is walked as a
// predicate-only one. The scope answers a Result; Incomplete - the scope
// keeps no listing - sends the checks down the admitted units consulting
// isObjectNeeded per entry. The two
// halves agree by contract over a key table defining each id once
// (DuplicateDefinition is the finding otherwise: the lookup reaches one of
// the slots, the walk every one): an enumerated object the scope refuses
// through isObjectNeeded is reached and dropped by the funnel. The
// position handed to the sink's visit is not read - every table resolves
// the id itself. A scope admitting none of the set's resident units, or
// answering Ok with no object delivered while not admitting the null id,
// refuses the call with InvalidConfig (Select's rule for an empty
// selection), `data` the findings the structural gate reported before it.
struct DNA3ALGO_API_TYPE ValidationScope : n2io::ImageFilter {
    DNA3ALGO_API_MEMBER ~ValidationScope() override;

    virtual bool isObjectNeeded(n2io::PersistentId id) const = 0;
    virtual Result enumerateObjects(ObjectEnumerator* sink) const = 0;
};

// The stock scope over the unit axis alone: admits every object and every
// unit whose type is listed (both lists copied at construction), a list of
// unit ids narrowing the listed types to the units whose id is listed - a
// unit the dna3 schema declares Singleton stays admitted; a type
// the schema does not declare (an extension's) is narrowed by its id.
// Keeps no listing: enumerateObjects answers Incomplete. "Only the RBF
// solvers" is UnitTypeScope over dna3::units::rbfSolverIdTable under the
// default config.
class DNA3ALGO_API_TYPE UnitTypeScope : public ValidationScope {
public:
    DNA3ALGO_API_MEMBER UnitTypeScope(av::ArrayView<const n2io::UnitType> types, dna3::MemoryResource* memRes = nullptr);
    DNA3ALGO_API_MEMBER UnitTypeScope(av::ArrayView<const n2io::UnitType> types,
                                      av::ArrayView<const std::uint32_t> lods,
                                      dna3::MemoryResource* memRes = nullptr);
    DNA3ALGO_API_MEMBER UnitTypeScope(UnitTypeScope&&) noexcept;
    DNA3ALGO_API_MEMBER UnitTypeScope& operator=(UnitTypeScope&&) noexcept;
    UnitTypeScope(const UnitTypeScope&) = delete;
    UnitTypeScope& operator=(const UnitTypeScope&) = delete;
    DNA3ALGO_API_MEMBER ~UnitTypeScope() override;

    DNA3ALGO_API_MEMBER bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override;
    DNA3ALGO_API_MEMBER bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range,
                                               const n2io::FilterContext* context) const override;
    DNA3ALGO_API_MEMBER bool isObjectNeeded(n2io::PersistentId id) const override;
    DNA3ALGO_API_MEMBER Result enumerateObjects(ObjectEnumerator* sink) const override;

private:
    struct Impl;
    dna3::ScopedPtr<Impl, dna3::PolyAllocatorDestroy<Impl>> pImpl;
};

// The stock scope over the object axis alone: admits and enumerates the
// members - a Selection's or an id list's non-null ids, copied at
// construction; the null id is never a member - and admits every unit: the
// filter is handed a unit's position, not its content, and a joint's or a
// mesh's auxiliary entry may sit in any fragment of its asset. "This joint
// after the edit" is SelectionScope over its id under the default config.
class DNA3ALGO_API_TYPE SelectionScope : public ValidationScope {
public:
    DNA3ALGO_API_MEMBER SelectionScope(const Selection& selection, dna3::MemoryResource* memRes = nullptr);
    DNA3ALGO_API_MEMBER SelectionScope(av::ArrayView<const n2io::PersistentId> ids, dna3::MemoryResource* memRes = nullptr);
    DNA3ALGO_API_MEMBER SelectionScope(SelectionScope&&) noexcept;
    DNA3ALGO_API_MEMBER SelectionScope& operator=(SelectionScope&&) noexcept;
    SelectionScope(const SelectionScope&) = delete;
    SelectionScope& operator=(const SelectionScope&) = delete;
    DNA3ALGO_API_MEMBER ~SelectionScope() override;

    DNA3ALGO_API_MEMBER bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override;
    DNA3ALGO_API_MEMBER bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range,
                                               const n2io::FilterContext* context) const override;
    DNA3ALGO_API_MEMBER bool isObjectNeeded(n2io::PersistentId id) const override;
    DNA3ALGO_API_MEMBER Result enumerateObjects(ObjectEnumerator* sink) const override;

private:
    struct Impl;
    dna3::ScopedPtr<Impl, dna3::PolyAllocatorDestroy<Impl>> pImpl;
};

// Runs the checks `config` selects (null = the default ValidationConfig)
// over the subject `scope` admits (null = the whole subject), forwarding
// findings to `sink`. With a null sink the walk stops at the first Error
// (cheap pass/fail gate). Warnings are reported, never gated: Ok when no
// Error was found, ValidationFailed otherwise - and, the run ending at the
// fragment whose sets overflow it, where the DNA's fragments state more LOD
// set entries than one validate can address. `data` = findings reported (both severities); a
// stopped walk undercounts by design.
//
// The Fragment overload validates one fragment as the whole of its asset
// (see ValidationConfig::foreignReferences for partial containers). The DNA
// overload checks each asset alone - over all of its loaded fragments
// together, as if nothing else were loaded: references resolve and
// cross-object lookups span the asset's fragments, its invariants (a rooted
// joint hierarchy, descriptor agreement) are checked once over them, a
// reference stamped with another asset is ReferenceForeignAsset, and
// another asset loaded beside it changes none of its findings. Across
// assets, an id two assets' tables define is DuplicateDefinition and a
// composition's checks - the Composition* codes and the agreement of
// its members' conventions - run over every fragment. Over the DNA whole,
// whatever the assets, a fragment holding an earlier one's (assetId,
// fragmentId) is DuplicatePartition. The findings come asset by asset in
// the order the assets' first fragments are loaded, then the cross-asset
// definitions, then the compositions', then the fragments holding an
// earlier one's pair.
//
// `memRes` backs every internal allocation; nullptr = the pma default
// resource. Nothing allocated outlives the call.
//
// Each fragment first passes
// dna3::Fragment::validate(Structural) before any
// typed read; a failing fragment reports StructuralInvalid and its
// semantic checks are skipped, so a crafted file cannot drive
// out-of-bounds reads through the walk. That gate runs INSIDE this
// explicit validate call only - no other operation pays for it.
DNA3ALGO_API Result validate(const dna3::Fragment& fragment,
                             const ValidationConfig* config = nullptr,
                             const ValidationScope* scope = nullptr,
                             IssueSink* sink = nullptr,
                             dna3::MemoryResource* memRes = nullptr);
DNA3ALGO_API Result validate(const dna3::DNA& dna,
                             const ValidationConfig* config = nullptr,
                             const ValidationScope* scope = nullptr,
                             IssueSink* sink = nullptr,
                             dna3::MemoryResource* memRes = nullptr);

}  // namespace dna3algo
