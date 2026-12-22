// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "riglogic5/Defs.h"
#include "riglogic5/riglogic/Compilation.h"
#include "riglogic5/riglogic/Configuration.h"
#include "riglogic5/riglogic/EvaluationPlan.h"
#include "riglogic5/riglogic/Modules.h"
#include "riglogic5/riglogic/Stats.h"
#include "riglogic5/types/AddressSpace.h"
#include "riglogic5/types/Aliases.h"
#include "riglogic5/types/Status.h"

#include <cstddef>
#include <cstdint>
// Visual Studio 2015's <iterator> reaches <xlocale>, which C4365 flags.
#ifdef _MSC_VER
    #pragma warning(push)
    #pragma warning(disable : 4365 4987)
#endif
#include <iterator>
#ifdef _MSC_VER
    #pragma warning(pop)
#endif

namespace rl5 {

class RigInstance;

// Addresses resolved once by `RigLogic::bind`. Empty until bound; valid while the rig generation
// it was bound at is current. `slots` are the resolved positions in bind order, opaque numbers an
// integrator forwards into `address()` over `RigInstance::values` for call-free per-element access.
class RL5API_TYPE Binding {
private:
    explicit Binding(MemoryResource* memRes);

public:
    RL5API_MEMBER ~Binding();
    RL5API_MEMBER static Binding* create(MemoryResource* memRes = nullptr);
    RL5API_MEMBER static void destroy(const Binding* instance);

    RL5API_MEMBER AddressSpace addressSpace() const;
    RL5API_MEMBER ConstArrayView<Slot> slots() const;
    RL5API_MEMBER Generation generation() const;

private:
    friend class RigLogic;
    struct Impl;
    ScopedPtr<Impl, PolyAllocatorDestroy<Impl>> pImpl;
};

struct AddressSpaceSlots;

// One control type's controls holding a slot, ascending by id, each id formed as a walk reaches it on the rig's Control
// slot pages; the list and its iterators are good for the rig generation the list was taken at, and a walk reads the
// rig, a call on it under the rig's thread contract. A walk whole within that generation yields `length()` ids, each
// once, in the type's entries plus the Control pages.
class RL5API_TYPE ControlList {
public:
    // `*` and `++` at the end are a defect, asserted, reading nothing; `*` there forms the null id.
    class RL5API_TYPE Iterator {
    public:
        // `*` forms the id it yields: a single pass, no reference to an element.
        using iterator_category = std::input_iterator_tag;
        using value_type = PersistentId;
        using difference_type = std::ptrdiff_t;
        using pointer = const PersistentId*;
        using reference = PersistentId;

        RL5API_MEMBER PersistentId operator*() const;
        RL5API_MEMBER Iterator& operator++();

        Iterator operator++(int) {
            const Iterator at = *this;
            ++*this;
            return at;
        }

        bool operator==(const Iterator& other) const {
            return (page == other.page) && (entry == other.entry);
        }

        bool operator!=(const Iterator& other) const {
            return !(*this == other);
        }

    private:
        friend class ControlList;

        Iterator(const AddressSpaceSlots* control_, ControlType controlType_, std::size_t page_, std::uint32_t entry_) :
            control{control_},
            controlType{controlType_},
            page{page_},
            entry{entry_} {
        }

        const AddressSpaceSlots* control;
        ControlType controlType;
        std::size_t page;
        std::uint32_t entry;
    };

    ControlList() :
        control{nullptr},
        controlType{},
        numControls{} {
    }

    ControlList(const AddressSpaceSlots* control_, ControlType controlType_, std::size_t numControls_) :
        control{control_},
        controlType{controlType_},
        numControls{numControls_} {
    }

    std::size_t length() const {
        return numControls;
    }

    RL5API_MEMBER Iterator begin() const;
    RL5API_MEMBER Iterator end() const;

private:
    const AddressSpaceSlots* control;
    ControlType controlType;
    std::size_t numControls;
};

// The compiled rig: the published units of the fragments it is made of, one per compute module and (fragment, LOD),
// the slot bases of its address spaces, and the evaluation plan derived from the modules' declared
// ports. One rig holds every fragment it is made of (`Configuration::composition`), of whichever asset, on one
// LOD axis (LOD is per lane), each evaluated there at a LOD of its own; its copies are an
// instance's lanes and a mixed crowd is one rig per character definition. The library schedules no
// thread; the contract is the rig's: a rig is shared read-only between evaluations, so any number of its
// instances evaluate concurrently, each instance driven by one thread at a time or by several threads
// over disjoint steps of its plan honouring `Step::dependencies`, each under a thread index of its own
// (every per-instance byte is the instance's, every module is const).
// Its published state changes only in `reserve`, `discard`, `retire`, `schedule` and the `Reservation::destroy` of a
// reservation open on it, which run on one thread per rig, need external synchronization against each other and overlap
// no call on the rig or on one of its instances but `compile` and `amend`. `compile` runs on any thread, any number at
// once over one reservation, each into a compilation of its own, where the fragment's reads may overlap - an in-memory
// fragment, or a streamed one whose image admits reads at once - and never beside a `reserve` into that reservation, its
// `discard` or its destroy; `amend` and `link` run on the
// thread holding their plan, beside any call but one on that plan or that compilation, `link` never beside a
// `reserve`, `retire` or `schedule`; an instance's setters, `setLOD` and `setLane` never
// overlap its `evaluate` or each other. `rebind` and `reconfigure` write their instance alone, allocating on that
// instance's memory resource: each runs while other instances of the rig evaluate, rebind and reconfigure - two
// that share a memory resource only where that resource may be called from two threads at once, as the
// library's own may - and never overlaps its own instance's `evaluate`, setters, `setLOD` or `setLane`. `setLOD`,
// `setLane`, `rebind` and `reconfigure` fall between evaluations, never between a LOD's Prepare step and the
// steps behind it: the lanes a Prepare step listed are the lanes those steps evaluate.
// No unit of a fragment lands or leaves during a `reserve` or a `compile` of it, nor during a `create`, a `validate`, the
// making of a `RigUnitsFilter` or a Restore check of `CompiledUnits::validate` over a DNA holding it.
// Every memory resource handed to a rig, or to a Compilation or an EvaluationPlan of it, is called from more than
// one of the threads above at the same time - the one of `reserve`, `retire` and `schedule`, one holding a plan,
// one compiling - and must be safe for that: `schedule` swaps tables between the rig and a plan, so a table moves
// from a plan into the rig and out of it into the plan of a later schedule, and is freed on the resource that
// allocated it wherever it is then. So each such resource outlives the rig and every plan scheduled into it.
class RL5API_TYPE RigLogic {
private:
    RigLogic(const Configuration& config, const Modules& modules, MemoryResource* memRes);

public:
    RL5API_MEMBER ~RigLogic();
    // Everything `create` refuses, with the Status and `data` the codes name, so a rig this accepts
    // `create` builds: an invalid Configuration, one naming a composition no fragment holds or an axis no fragment
    // declares a number of LODs on included (NotResident where the compositions table, the descriptor of a fragment on the axis
    // or a member's descriptor the composition's pairing reads is not resident), then a slot ceiling an
    // address space would exceed over the id tables `create` reserves, then a fragment whose sets `create` refuses (UnknownLOD),
    // then what compiling as `create` does refuses, which nothing short of compiling judges: a module's own data, a `guiMapping`
    // no fragment holds (GUIToRaw's), a port cycle, a second writer of a slot outside Transform. It judges nothing of the DNA's
    // content beyond those (that is `dna3algo::validate`'s) and keeps nothing. Null `config` means defaults.
    RL5API_MEMBER static Result validate(const DNA& dna,
                                         const Modules& modules,
                                         const Configuration* config = nullptr,
                                         MemoryResource* memRes = nullptr);
    // Reserves, compiles and publishes every module's unit of every (fragment, LOD) loaded in `dna` at the time of
    // the call, of the fragments the rig is made of (`Configuration::composition`), as a `reserve` of each id alone,
    // a `compile` of each and its `amend` into one plan, and one `link` and `schedule` behind them all do it, once. A create
    // refused over a restored unit is refused as any other, the refusal naming a module (`validate`), which the host sets
    // to Source (`Modules::setRepresentation`) to create again; a host that has turned the named module to Source and
    // receives the same refusal sets every module to Source, and a refusal that then stands is the source data's, which no
    // representation answers. Where the call
    // restores, a chunk at which the fragment's compiled form lists a module's unit unitless is compiled whatever is loaded
    // there, as no fetch brings it a unit. What is
    // listed and not loaded is pending, never refused: a module's unit is left uncompiled, and listed, where a unit the module
    // reads is not loaded, and where a port is UnknownObject for an object that may still be assigned the unit (`compile`),
    // while the other modules' units of that (fragment, LOD) are published; a unit whose `reserve` would answer NotResident is
    // neither compiled nor listed, as that reserve lists none; a unit whose read's place is undecided (`Ports::read`) for a unit
    // type of which the rig lists a unit that is not published and holds none is compiled, published and held back, in no plan
    // until a unit of that type is published and scheduled; a port's UnknownObject for any other object is the port's refusal,
    // the rig's, `validate`'s and `compile`'s (UnknownObject, the module's unit type in `data`). What the call left
    // uncompiled is compiled once it has loaded, by `reserve`, `compile`, `amend`, `link` and `schedule` on this rig. A fragment
    // whose descriptor is listed and not loaded is not read: neither reserved nor compiled here, NotResident at `reserve`, with
    // nothing assigned, and at the `compile` of a reservation taken while it was loaded, with no unit. Under a `composition` the
    // rig is made of its closure: the LOD row of every member asset it names is read here, a fragment of the asset attached or
    // not, and a fragment of an asset it does not name is not read. Of a fragment declaring no LOD and stating no LOD sets no id
    // table is reserved and its Singleton units alone are compiled: no object of it is the rig's, and GUIToRaw finds a
    // `guiMapping` it holds. Of a fragment declaring LODs whose stated sets hold none every chunk is a chunk stating no LOD,
    // its id tables reserved as theirs are, and its Singleton units alone are compiled, standing at every LOD it declares. A
    // fragment one of whose chunks' sets holds a LOD at or past the number of LODs it declares, or two of whose chunks state
    // one set holding a LOD, is refused (UnknownLOD) before anything is sized by a set, here, by `validate`, at `reserve` and
    // at `compile`, whatever the precondition below: the rig bounds what it sizes by a set itself. A chunk whose stated set
    // holds no LOD a LOD of the rig evaluates the fragment at, which a composition's member LOD map can leave, is not the rig's:
    // no id table of it is reserved and no unit of it compiled, GUIToRaw's included, so an object or a `guiMapping` it alone
    // states is none of the rig's. The DNA is not retained: what the rig reads of it later is copied here and at reserve (the
    // neutral joint transforms), what a unit's compile reads of the units at the chunks whose sets hold every LOD of its chunk's
    // in those chunks' own units
    // (`ComputeUnitFlags::Kept`), and what a module's compiles read of the fragment's DNA3 Singleton units in the module's
    // Singleton unit (`ModuleMetadata::singletonUnitTypes`, `CompilationId`), which this call compiles or restores ahead of
    // the fragment's chunks wherever those DNA3 Singleton units are loaded: kept data exist from the `schedule` that
    // publishes their unit and
    // are freed with the unit, by the plan holder, once a `schedule` left it out - a `retire` has never destroyed anything and
    // does not, only a `schedule` moves a unit out of the rig. So once this call has returned, no `compile` and no restore of
    // the rig reads a DNA3 Singleton unit of a fragment but the Required and through the module's Singleton unit,
    // except that a chunk compiled from source whose block of rows names a delta group its module's Singleton unit,
    // compiled from source, lacks reads the fragment's deltaGroupIdTable unit to tell a group added since from another
    // fragment's, and waits on it (NotResident) where that unit is listed and not loaded: the units at a chunk compiled, amended
    // and scheduled may be evicted under a rig whose other chunks arrive after that schedule, the DNA3 Singleton units but the
    // Required once the Singleton units reading them are published, and the DNA destroyed under a rig that evaluates. A
    // Singleton unit this call left listed, a DNA3 Singleton unit it reads listed and not loaded, is compiled by the
    // verbs at its id once that unit has loaded, and until it is published every compile of its module in that fragment answers
    // NotResident; a `reserve` or `compile` that needs a unit the rig did not keep answers NotResident - a compile's naming the
    // refusing module's unit type, not the unit - which the host answers by reserving again, then fetching the units the call
    // still reads: a compile reads the units at the chunks whose sets hold every LOD of its own and its module's Singleton
    // unit that the rig held published when its reservation was filled or that the same `compile` call compiled ahead
    // of it. A host discards a reservation (`discard`) once the compiles over it have ended, and neither discards nor fills it
    // again while one runs. A rig created whole lays its tables rig LOD by rig LOD from the coarsest, the DNA's fragments in
    // order inside each. The rig's number of LODs is read here, once: null where no fragment on the rig's axis declares one with
    // its descriptor loaded, as where the compositions table holding a `composition` is not loaded. Precondition, the caller's to
    // keep and not checked, here or at `reserve` and `compile`: the DNA, whole, has passed `dna3algo::validate(const dna3::DNA&,
    // ...)` with the default `ValidationConfig` and no Error, and what is resident at the call is that DNA arriving in parts
    // (dna3algo validates none with a unit listed and not loaded). What that guarantees, every fragment's structure and the
    // semantics over all of them, is not re-checked. A DNA that did not pass the structural gate (`DNA::validate` with
    // `ValidationTier::Structural`) is outside the contract: compiling or evaluating it is undefined. One that passed it and
    // that `dna3algo::validate` reports an Error for keeps every entry inside its spans, reading only what it wrote, and
    // returns: a refusal `validate` names, or a rig whose evaluation is meaningless; no case reported as an Error has code of
    // its own. Null is a refusal `validate` names, never a verdict on the precondition. An
    // integrator's `memRes`, here and at `RigInstance::create`, must honour the alignment it is asked for (the spaces' values and
    // the pool buffers are cache-line aligned); null means the library's own aligned resource.
    RL5API_MEMBER static RigLogic* create(const DNA& dna,
                                          const Modules& modules,
                                          const Configuration* config = nullptr,
                                          MemoryResource* memRes = nullptr);
    // While no compile of the rig runs. With a reservation still open on the rig, undefined: a Debug build trips the guard,
    // a Release build reads and writes freed memory.
    RL5API_MEMBER static void destroy(const RigLogic* instance);

    // The Configuration the rig was made with, as the caller handed it.
    RL5API_MEMBER Configuration configuration() const;
    // The rig's LODs (`Configuration::composition`): from LOD 0 through one below the largest LOD count the fragments on
    // its axis declared with their descriptor loaded at `create`, the rig's for its life and never empty.
    RL5API_MEMBER dna3::LODRange lods() const;
    // Advances once at a `schedule` that swaps its plan in - one whose link built a plan, brings a unit in, held back
    // or not, or leaves one of the rig's out - and at a `reserve` that assigns a slot. A refused call advances
    // nothing, and neither does an `amend`, a `link`, a `retire`, a `schedule` that swaps nothing - its link holding
    // no unit and leaving every unit of the rig in, at most ids with no unit that hold none back - or a `reserve`
    // that assigns no slot - every id table assigned already, or of no objects. What the rig hands out is good for
    // the generation it was taken at: a binding's slots, the views of `values` and of the plan's steps,
    // the rows an instance holds since its rebind.
    RL5API_MEMBER Generation generation() const;
    // Ok where `lod` has a plan: the schedule that put the rig's plans in place found every unit active there published
    // and in its plan, of every fragment the rig evaluates at a source LOD there, its unit at every chunk whose
    // stated set holds that source LOD, but the chunks at which the fragment lists no unit type of the module; a chunk whose
    // set has a gap at that source LOD is not among them. A unit not reserved, reserved and not arrived, or held back for
    // the stage its read waits at (`schedule`) leaves every LOD its chunk's set holds without a plan: an evaluate there runs
    // nothing and answers NotResident. A LOD at which no fragment's unit waits has a plan, the empty one where no unit is active
    // there; a fragment whose descriptor has not arrived holds no LOD back. The rig's own state, true also once DNA3 evicted the
    // bytes; good for the generation. NotResident where it has none, UnknownLOD past `lods().last`.
    RL5API_MEMBER Result resident(std::uint32_t lod) const;
    // Ok where every unit of the module registered under `unitType` active at `lod` answers Ok by `resident(CompilationId)`,
    // the Singleton unit where a chunk active there is not one the fragment lists no unit type of the module at, as the
    // rig's standings are now: good until the next `reserve`, `retire` or `schedule`; else NotResident.
    // UnknownUnitType for a unit type no module of the rig is registered under, ahead of UnknownLOD past `lods().last`.
    RL5API_MEMBER Result resident(std::uint32_t lod, UnitType unitType) const;
    // NotResident where the unit `id` names holds a LOD back, as the rig's standings are now - not reserved, reserved and
    // not published, retired, or held back for the stage its read waits at - and where the rig has not read its fragment's
    // descriptor. A unit whose compile by the host refused is listed and not published: the rig keeps no compile's
    // verdict, the host holds it (an UnknownObject for an object of a fragment the rig was not shown yet is cured by that
    // fragment's reserve). Else Ok: published, at a chunk the fragment lists no unit type of the module at, at a chunk stating no
    // LOD, or a Singleton unit of a module reading none of the fragment's DNA3 Singleton unit types. Good until the next
    // `reserve`, `retire` or `schedule`. UnknownFragment and UnknownUnitType as `retire` answers them, then UnknownLOD for
    // an id naming no unit of the fragment's chunks or one of a chunk whose set holds no LOD a LOD of the rig evaluates the
    // fragment at, as `reserve` answers it: no call makes that unit the rig's.
    RL5API_MEMBER Result resident(CompilationId id) const;

    // The rig's values are the authored, immutable ones; an instance's are the frame's. One float per
    // slot in the space's layout, copied from the id tables at reserve:
    // Transform holds every joint's neutral translation, rotation (in the rig's RotationType: the
    // quaternion XYZW, or the Euler angles as the Transform attributes hold them, in the fragment's unit
    // and sequence) and scale at the attributes' slots. At rest the two differ: an instance's Transform
    // slots are deltas from these, so a fresh instance reads zero (the identity W) where the rig reads
    // the authored value. A space without authored values answers an empty view and holds no storage:
    // an instance's values there are absolute. Read by no step and never written, so the view is const.
    RL5API_MEMBER ConstArrayView<float> values(AddressSpace addressSpace) const;

    // The four verbs a unit - one module's of one (fragment, LOD), named by a CompilationId - arrives and leaves
    // by, and the two that link a plan over the rig's units and schedule it, residency itself being the caller's:
    // `reserve` and `compile` read the fragment's units, `amend`, `link`, `retire` and `schedule` read nothing of it.
    // No call of the rig, `create` and the restores these verbs make included, fetches a unit or asks the host to: each reads
    // the units loaded at the call alone, and one it needs that is listed and not loaded is NotResident (pending at
    // `create`) until the host brings it.
    // The units of one (fragment, LOD) arrive in any order; a LOD has a plan from the `schedule` that finds every
    // unit serving it published (`resident`), and a lane there runs, by the chunks declared for it
    // (`ChunkConfig::lods`), the steps of every unit whose chunk's set holds the fragment's source LOD there. A rig holding
    // the units of some of a fragment's chunks alone has no plan at a LOD another chunk's set holds. A step reading a slot whose
    // writer's unit has no step there reads its neutral. `schedule` alone changes a plan, by what it publishes and `retire`
    // dropped, and orders it once: where its LOD comes to have one or its steps change. `reserve` assigns the slot bases of every
    // (fragment, LOD) an id of `ids` names, each id table once and whichever unit of the (fragment, LOD) is reserved (one not
    // loaded at an earlier reserve is assigned by the first that finds it), lists each id's unit among the rig's (`resident`),
    // where its `unitId`'s chunk states a LOD and, for a Singleton unit, whatever LODs the fragment declares, and fills
    // `reservation`, which it opens (`discard`), closing the opening it held
    // of this rig. It changes no plan. A table takes the next base of its space in the order it is reserved, the highest chunk of
    // `ids` first: a host that reserves LOD by LOD from the coarsest, at each the chunks whose stated sets first hold a LOD it
    // evaluates the fragment at there (the chunks stating no LOD at the coarsest), the fragments of each LOD in the DNA's order,
    // holds every table where a rig created whole holds it; any other order is valid, and a compiled unit restores in each, its
    // compile NotResident while an own table it lists or an object it names may still be assigned (`compile`).
    // It is checked as one: the first refusal assigns, lists and fills nothing, and names no id; null
    // `reservation` is NullArgument, and one holding an opening of another rig ReservationOpen: the host discards it there first.
    // Every id names `fragment`, another asset or fragment id being UnknownFragment, and a unit type a module of the rig is
    // registered under or that names a module's Singleton unit, any other being UnknownUnitType. `fragment` need be in no
    // DNA and need not have been attached at
    // `create`: the rig takes any fragment of its database - every one with no `composition`, keyed by its asset and fragment
    // ids, and under one those of the composing asset and of the member assets the composition names; any other is
    // UnknownFragment. A fragment whose number of LODs `create` did not read is paired with the rig's LODs by its first `reserve`
    // as `create` pairs one, a member's from the row `create` read; one on the rig's axis declaring more LODs than the rig's is
    // UnknownLOD, the rig's number being `create`'s, and so is one whose sets `create` refuses or, on a 32-bit build, one naming
    // more chunks than a std::size_t holds a standing of each of the rig's modules at. A `unitId` is a chunk of the sets the
    // fragment states, or, under a type naming a module's Singleton unit, 0, which reserves no id table: one at or past the
    // chunks they name, or past 0 under a Singleton unit's type, is UnknownLOD, and so is one of a chunk whose set holds no LOD
    // a LOD of the rig evaluates the fragment at, under the pairing this call gives the fragment; a chunk stating no LOD is
    // reserved like any and compiled by no module; a fragment stating no sets names no chunk, so any chunk id of it is
    // UnknownLOD. NotResident where the fragment's descriptor is listed and not loaded, at any unit id, its sets unread, and
    // where the slot widths of an id table an id's module compiles its unit from (`ModuleMetadata::unitTypes`) wait for a unit
    // listed and not loaded: under another module's reserve that table alone is left unassigned. Where the fragment's
    // compiled-metadata unit stands (the Metadata check of CompiledUnits::validate accepts it) a table it lists, its id table
    // loaded and its widths waiting, is reserved at the length it lists, and its objects are assigned inside that span by the
    // create, or the first reserve of the fragment, that reads its widths, from their source units or from the published unit at
    // its id that keeps them (an ML unit restored there), a tail they leave unaddressed; a span they pass, its listed length
    // damaged, is laid again at the length they take, grown in place where it ends its space, and a unit restored against the old
    // span compiles from source at its next compile. A slot ceiling is SlotCeilingExceeded. The reservation carries to `compile`
    // every other fragment of `fragment`'s asset the rig was shown, by `create` or by a `reserve` answered Ok, that may still
    // bring it objects, as the call that last read it found: its descriptor unread, or an id table it lists at a chunk the rig
    // holds, stating a LOD, whose objects the rig has not assigned. `compile` creates and fills the unit of the module of each id
    // of `ids`, writing only into `compilation`: it replaces the units the compilation held with one entry an id, the ids of
    // Singleton units first and then the others, each in the order of `ids`, so a fragment's first reserve naming its Singleton
    // ids beside its chunk ids compiles both in one call, each holding what a call of that id alone answers where the
    // reservation's picture held the call's Singleton units, the module's unit type in the Result of a refusal
    // (`Compilation::result`), and answers the first refusal in that order, else Ok. One call is one pass: a restore refused
    // falls to the compile from source of that id in the call. A refused id leaves its entry no unit and changes no other id's. A
    // repeated id compiles twice and the later entry stands, `amend` destroying the earlier's unit. An empty `ids` checks the
    // fragment's sets, empties the compilation and answers Ok with no entry, so `amend` answers StaleReservation over it. The
    // call lists the fragment's units and checks its compiled form once for all its ids and keeps neither past its return, so a
    // unit landing, leaving or rewritten between two calls over one reservation is the second's to find: a host names an
    // arrival's ids in one call, one compiling on several threads each thread's part of them. An id the reservation does not
    // hold, or a reservation not filled by this rig for `fragment`, the object its reserve was handed, is StaleReservation, null
    // `compilation` NullArgument and a fragment whose sets `create` refuses UnknownLOD, the first id's unit type in `data`, the
    // compilation untouched. A module the fragment lists no unit type of at that chunk (`ModuleMetadata::unitTypes`), or, for its
    // Singleton unit, no DNA3 Singleton unit type of (`ModuleMetadata::singletonUnitTypes`), is not asked and the id answers Ok
    // with no unit. It resolves against the reservation's picture alone: an object unassigned at its reserve is unknown to it
    // whatever a later reserve assigned, until the unit is reserved again. A unit's ports name objects of the id tables of other
    // LODs of its fragment as well, which hold slots once any unit of that (fragment, LOD) was reserved: a host reserves one unit
    // of every (fragment, LOD) whose id tables have loaded ahead of its compiles. NotResident, the unit to be reserved and
    // compiled again once more has loaded or been reserved, where a unit the module reads is listed and not loaded and where a
    // port names an unknown object that may still be assigned: one of `fragment` itself, where a chunk whose stated set holds
    // every LOD the unit's chunk states lists an id table whose objects the reservation had not assigned, or one of a fragment
    // the reservation carries, at any chunk - dna3algo::validate reports an object not active at a LOD of a unit naming it
    // (InactiveReferenceAtLOD) and a reference to another asset (ReferenceForeignAsset), so a unit of a window of LODs never
    // waits on a table only finer LODs load, and valid data names no object only another fragment's chunk its LODs cannot need
    // holds; UnknownObject for an unknown object of any other fragment, one of another asset and one the rig was never shown
    // included, a refusal naming no object - a module's own lookup, a null id - being taken as `fragment`'s; ModuleRefused where
    // the module refuses its data, RotationSequenceNotSupported where it needs kernels of a rotation sequence this build does not
    // support. An id's Ok carries in `data` whether the fragment holds the configured `guiMapping`, which GUIToRaw's unit alone
    // checks, and the call's Ok the first such `data` that is not zero: a mapping no fragment holds is `create`'s and
    // `validate`'s refusal, which no verb checks. `amend` hands the unit of every entry of the compilation answered Ok to `plan`,
    // in the entries' order, and leaves the compilation empty and the plan with no link: a unit the plan held under the same id
    // is destroyed here, an entry with no unit hands over its id with none, and a refused entry hands over nothing. It writes
    // nothing of the rig. StaleReservation for a compilation holding no entry of a compile by this rig answered Ok, StalePlan for
    // a plan holding another rig's units, NullArgument for either null, each leaving the compilation, the plan and the rig as
    // they were. `link` builds in `plan` the plans over the rig's units, less the retired and those an id of the plan replaces,
    // and the plan's own behind them, destroying first what a schedule left in it, and writes nothing of the rig: the plans of
    // the LODs that gain or lose steps by what the plan holds and `retire` dropped since the rig's were last scheduled, the rig's
    // LODs evaluating a fragment at a LOD such a unit's chunk's set holds, are built, the others taken as they stand. A unit
    // whose read's place is undecided (`Ports::read`) for a unit type of which the rig lists a unit that is not published and the
    // plan holds none - none published yet, or every one retired since - is no refusal: it is published and held back, the finer
    // units of its module of the fragment with it, and the plans are built around it as `create` builds them over the same units
    // - every link asks about it again, so the one over the amend of a unit of that type places it; the host neither retires it
    // nor compiles it again. The units serving a LOD are checked where its plan is built: a fault among them while one of them
    // waits is the refusal of the link that would give the LOD its plan. A refusal of the plan (PortCycle - a cycle among the
    // units, or a read whose place no unit type the rig lists a unit of decides, that of a unit held back whose stage type's
    // listing a `retire` took included -, SlotWrittenByModule, ModuleRefused, the unit type it is over in `data`) leaves the plan
    // its units and no link, the rig untouched, so the same link refuses again; a PortCycle over a cycle among the units leaves
    // in the plan the units `EvaluationPlan::cycles` names. The holder removes the plan's units of that type
    // (`EvaluationPlan::remove`), or every unit it holds where it holds none of that type, and links again, the sync point
    // retiring the removed ids behind the schedule; a plan holding none, refused over what a `retire` dropped, links once the
    // sync point retires the rig's units of that type as well. StalePlan for a plan holding another rig's units, NullArgument for
    // null. `retire` drops a published unit and destroys nothing: one the plans run, in a plan or held back, stays - its steps
    // running on - until a `schedule` leaves it in the plan scheduled. The slots its steps wrote read neutral - zero, except
    // quaternion rotation attributes (the identity) and Mask weights (1.0) - in every instance from its rebind behind that
    // schedule on. Those slots stay the modules', closed to a setter, and the slot bases stay: an object keeps its slot for the
    // rig's life, so the unit reserved, compiled and amended again evaluates at the same slots, and a rig that reserves ever
    // other (fragment, LOD)s grows towards a space's ceiling of 65535 slots. The unit stays listed. Of a unit listed and not
    // published - one retired before, a reservation given up - `retire` takes the listing and changes no plan: the LODs it serves
    // wait for it still. A unit amended under the id into a plan is untouched: the schedule of a link behind the retire publishes
    // it, listing it again, and `EvaluationPlan::remove` gives it up. A unit that is not listed has nothing to drop and the call
    // changes nothing. UnknownFragment for a fragment the rig was never shown, UnknownUnitType for a unit type no module is
    // registered under, UnknownLOD for a LOD past the fragment's `numLODs`, for a chunk whose set holds no LOD a LOD of the
    // rig evaluates the fragment at and for a fragment `create` did not pair and no `reserve` answered Ok for.
    // `schedule` publishes the plan's units and swaps its plans in, never a thread, advancing the generation where it
    // swaps (`generation`), and leaves in `plan` no plan and the units the rig no longer keeps, the
    // retired and those an id of the plan replaced, or, where it swaps nothing, the link it was handed; it allocates
    // and frees nothing. StalePlan, nothing changed, where `plan` holds no link made by this rig since its last `reserve`,
    // `retire` or `schedule` that answered Ok: the holder links again, the plan keeping its units; ReservationOpen,
    // nothing changed, where the link leaves out a unit of the rig - retired, or replaced by an id of the plan - of a
    // fragment a reservation is open for: the host discards that fragment's reservations and schedules the same link;
    // NullArgument for null. Until it answers Ok the rig is the one of the last `schedule` that did, or of `create`: `evaluate`
    // and `rebind` answer as they did and run those plans whole, a retired unit's steps still and an amended unit's not yet, and
    // `resident(lod, unitType)` answers for an id retired since as for one listed and not published. A host that never calls it
    // changes no plan and frees no retired unit a plan runs. An instance behind the generation a verb advanced evaluates nothing
    // until it rebinds: at one sync point an integrator schedules the plan its worker linked, retires what left, reserves what
    // newly arrived and rebinds once; between sync points the worker compiles, amends into the plan and links it. A unit reads
    // its own module's units at its own and coarser LODs alone, so no verb compiles again, reads, changes or makes stale - its
    // compiled reads predating a dependency's arrival or retirement - another published unit.
    RL5API_MEMBER Result reserve(const Fragment& fragment, ConstArrayView<CompilationId> ids, Reservation* reservation);
    RL5API_MEMBER Result compile(const Fragment& fragment,
                                 const Reservation& reservation,
                                 ConstArrayView<CompilationId> ids,
                                 Compilation* compilation) const;
    RL5API_MEMBER Result amend(Compilation* compilation, EvaluationPlan* plan) const;
    RL5API_MEMBER Result link(EvaluationPlan* plan) const;
    RL5API_MEMBER Result retire(CompilationId id);
    RL5API_MEMBER Result schedule(EvaluationPlan* plan);
    // Closes the opening `reservation` holds of this rig and empties it: a compile over it answers StaleReservation.
    // On the thread of `reserve`, once every compile over it has returned. StaleReservation, nothing changed, for a
    // reservation holding no reserve by this rig; NullArgument for null.
    RL5API_MEMBER Result discard(Reservation* reservation);
    // The cook's call. Writes into `fragment` (a Mutable backing with rl5::CompiledUnits attached; saved Canonical
    // behind it), through ComputeModule::dump, the compiled unit of every unit the rig holds published of it whose
    // module names a compiledUnitType, then the compiled-metadata unit: the fragment's compiled set is replaced, a
    // compiled unit this dump does not write evicted. All or nothing. Null: NullArgument. UnknownFragment for a fragment
    // the rig holds no entry of; ModuleRefused, `data` zero, nothing written, for a backing not Mutable, a source unit
    // Dirty, no attached schema declaring a unit it writes at the fragment's file version, or one held that is not Ready
    // at its declaration's unit version, shorter than its head or with an
    // array outside its bytes: a module is listed at its own block layout and the rig's instruction set and storage type,
    // an adapted unit laid as a compile under them lays it, a widened one holding its cooked halves widened. A module's refusal
    // is returned as it gave it, and the metadata unit's write refused is ModuleRefused, `data` zero: the image is restored byte
    // for byte as it was before the call. On the thread of `reserve`.
    RL5API_MEMBER Result dump(Fragment* fragment) const;
    // The cook's call for a stated target: the fragments of the composition (those of `dna`, null: NullArgument, the rig is
    // made of) each dumped as `dump(Fragment*)` dumps it, every other fragment left as it is, by a rig `create` makes of
    // `dna` and `modules` (its precondition is `create`'s), made for `target` read as stated,
    // never resolved on this machine: `cpu.instructionSet` a set, never Any (InvalidConfiguration as for a Configuration
    // `create` refuses), the one whose block layout (`blockLayoutOf`) the units are laid in, a set this build lacks
    // included; `cpu.floatingPointType` the storage type of their typed values. The rig runs the set this build and machine
    // run whose block layout is that one (SSE for a NEON target on x86), and its form records that set as the one the cook
    // ran. The rig compiles every unit from source: a cook the fragments hold is replaced, never restored, and a compiled unit
    // whose source units the DNA no longer holds goes with the cook it belonged to (no restore takes it). A member asset the
    // composition names of which `dna` holds no fragment refuses nothing, as at `create`. Nothing is substituted:
    // CompiledUnitRefused, `data` BlockLayout, where they run no such set, Build where they write no such storage type. A rig
    // `create` refuses is `validate`'s Result. All or nothing: on any refusal every fragment holds, byte for byte, what it held
    // before the call. `memRes` holds the rig and a capture of each fragment's image (null: the library's own aligned resource).
    RL5API_MEMBER static Result dump(DNA* dna,
                                     const Modules& modules,
                                     const Configuration& target,
                                     MemoryResource* memRes = nullptr);

    // Empty for a type past `ControlType::Extension`. A call walks every Control slot page.
    RL5API_MEMBER ControlList controls(ControlType controlType) const;
    // Resolves the addresses into `binding`, replacing whatever it held. Joints are addressed per
    // attribute: `joints[i]` pairs with `attributes[i]`.
    RL5API_MEMBER Result bind(Binding* binding, AddressSpace addressSpace, ConstArrayView<PersistentId> objects) const;
    RL5API_MEMBER Result bind(Binding* binding,
                              AddressSpace addressSpace,
                              ConstArrayView<PersistentId> joints,
                              ConstArrayView<JointAttribute> attributes) const;

    RL5API_MEMBER const EvaluationPlan* plan() const;

    // Every step of every LOD some lane is at, in plan order, as thread 0: one module call per stretch of steps
    // that are consecutive chunks of one unit. Refused, with nothing evaluated: a null instance (NullArgument),
    // one of another rig or behind the rig's generation (StaleGeneration), one with a lane at a LOD that has no plan
    // (NotResident, `resident`): no lane runs.
    RL5API_MEMBER Result evaluate(RigInstance* instance) const;
    // One step, or the given steps in the order given, of one LOD's plan over the lanes at that LOD, for an
    // integrator that threads by the plan: `thread` is the caller's index (`RigInstance::create`), and two calls at
    // once under one index, the default 0 included, share that index's one pool buffer whatever units they dispatch:
    // a caller defect, undefined. Listed steps
    // that stand directly behind one another in the list and in the plan and are consecutive chunks of one unit
    // are one module call. Dependencies are the caller's: a step not evaluated this frame leaves its slots as
    // they are, so later steps read the previous frame's values, not the neutral; evaluate(instance) honours
    // every dependency. Refused, with nothing evaluated: a null instance (NullArgument), one of another rig or
    // behind the rig's generation (StaleGeneration), a `thread` at or past the instance's `threads`
    // (UnknownThread), a LOD past `lods().last` (UnknownLOD), a LOD that has no plan (NotResident, `resident`), a
    // step its list does not hold (UnknownStep): a LOD with a plan no published unit reaches has the empty list.
    RL5API_MEMBER Result evaluate(RigInstance* instance, std::uint32_t lod, std::uint32_t step, std::uint32_t thread = 0u) const;
    RL5API_MEMBER Result evaluate(RigInstance* instance,
                                  std::uint32_t lod,
                                  ConstArrayView<PlanIndex> steps,
                                  std::uint32_t thread = 0u) const;
    // Brings a stale instance to the current generation: re-sizes its spaces keeping its set values,
    // keeps every unit state compatible with its unit (`ComputeState::compatible`), remakes the rest and
    // destroys those of units the rig no longer holds. Onto a later generation of the rig it was bound to,
    // every module-written slot of every lane starts neutral.
    RL5API_MEMBER Result rebind(RigInstance* instance) const;
    // `rebind` onto `numLanes` lanes and `numThreads` callers, read as `RigInstance::create` reads its two: the
    // lanes of both counts keep their values and their LOD, a lane added starts as `create` gives it, every slot
    // neutral and at LOD 0, and a smaller count drops the last lanes. An instance behind the rig's generation, or
    // of another rig, is brought to this rig in the same call, as `rebind` ahead of the call brings it. Every view
    // of the instance's values taken before the call is dead; while it runs the instance holds one address
    // space's rows twice and never two sets of unit states. Where the instance is this rig's, at its generation
    // and laid out for both counts, the call changes and allocates nothing. Null `instance` is NullArgument.
    RL5API_MEMBER Result reconfigure(RigInstance* instance, Lane numLanes, std::uint32_t numThreads) const;
    // Null `stats` is ignored: nothing is written.
    RL5API_MEMBER void stats(Stats* stats) const;

private:
    friend class Reservation;
    friend struct RigLogicAccess;
    struct Impl;
    ScopedPtr<Impl, PolyAllocatorDestroy<Impl>> pImpl;
};

}  // namespace rl5

namespace pma {

template<>
struct DefaultInstanceCreator<rl5::RigLogic> {
    using type = FactoryCreate<rl5::RigLogic>;
};

template<>
struct DefaultInstanceDestroyer<rl5::RigLogic> {
    using type = FactoryDestroy<rl5::RigLogic>;
};

template<>
struct DefaultInstanceCreator<rl5::Binding> {
    using type = FactoryCreate<rl5::Binding>;
};

template<>
struct DefaultInstanceDestroyer<rl5::Binding> {
    using type = FactoryDestroy<rl5::Binding>;
};

}  // namespace pma
