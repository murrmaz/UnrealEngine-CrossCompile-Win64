---
name: editor-source-control
description: "Source-control work in the editor: status queries, changelists, submitting, syncing, reverting, resolving conflicts, branches, revision history, and loading prior revisions of assets or OFPA actors."
---

USE THE EDITOR'S SOURCE CONTROL
- Prefer SourceControlHelpers to running p4, lore or another client
  from execute_python. The helpers use the editor's connection settings
  and reload the packages an operation changes.
- The tools are named SourceControlHelpers.<Function>. In
  execute_python the class is unreal.SourceControl and its functions
  are snake_case, for example unreal.SourceControl.create_changelist.
- For an operation SourceControlHelpers does not offer, p4.exe or
  lore.exe can still be run. The shell's defaults may differ from the
  editor's, so use what QueryProvider reports: pass p4 its Port, User
  and Client, and run lore in its WorkspacePath.
- SourceControlHelpers.QueryProvider reports the provider, user,
  workspace and branch. Check it first: Perforce groups pending files in
  changelists, Lore submits without changelists and has branches.
- When QueryProvider reports Enabled as No, revision control may be
  disabled or the provider may need configuration. Ask the user to
  check Revision Control > Connect to Revision Control. For Git, check
  that the project is in a recognized repository. Don't retry the
  operation or call Connect until the provider is enabled.
- When QueryProvider reports Enabled as Yes and Connected as No, call
  Connect. When it fails, tell the user its error; they may need to
  restart the editor. Running p4 or lore does not reconnect the editor.
- Functions documented as async return a result to await. The others
  block and run on the game thread only.
- Confirm with the user before calling a function that discards or
  publishes work: SubmitChangelist, SubmitChanges, Revert, Delete,
  ResolveTheirs, SwitchBranch, MergeBranch, DeleteBranch or
  RestoreAsLatest.

IDENTIFYING FILES
- GetAssetSourceControlState, ListAssetRevisions and LoadAssetRevision
  take content paths. The other functions take content paths or
  absolute or relative file paths, so they also work on Verse, config
  and project files.
- Functions with a Repository argument use the project's repository
  when it is empty. In a workspace with several repositories, pass the
  root directory of the one to use.

EDITOR OPERATIONS AUTO-INTEGRATE WITH SOURCE CONTROL
- Saving, moving, renaming, and deleting assets through the editor's
  asset and scene tools automatically check out, mark for add/delete,
  and reflect renames in source control. Explicit check-out before
  these operations is unnecessary.
- Before editing a shared asset, call GetAssetSourceControlState to
  detect when another user holds an exclusive lock.
- QueryStates refreshes and reports the state of any files, such as
  whether they are checked out, conflicted or current.
  GetCheckedOutAssets lists the content assets that are open.

CHANGELISTS
- Only providers that use changelists, such as Perforce, have them. On
  Lore, ListChangelists raises; see SUBMITTING.
- A save opens files in the default changelist. CreateChangelist
  creates a changelist and moves files into it. MoveFilesToChangelist
  moves files into an existing pending changelist. Both move files that
  are already open; save first, then move.
- To find the changelist a file is in, or to check that a changelist is
  still pending, use ListChangelists and GetChangelistFiles.
- EditChangelistDescription replaces the description of a pending
  changelist. The default changelist's description cannot be edited.

SUBMITTING
- With changelists: SubmitChangelist validates a pending changelist and
  submits it, and fails with the validation errors when it does not
  pass. ValidateChangelist runs the same check without submitting.
- Without changelists: ValidateChanges validates the pending changes in
  the project's content directories, Config directory and project file,
  or in the whole project directory in UEFN, and SubmitChanges submits
  them with a description. Changes elsewhere in the repository, such as
  source files, are left out. SubmitChanges does not save or validate:
  save and run ValidateChanges first. Lore adds new files under the
  project root automatically, so they need no Add.
- SubmitChanges requires every pending conflict to be resolved: resolve
  each conflicted file, then call ResolveComplete, before submitting.
- A result that starts with "Invoked the Submit Tool" means the user
  finishes the submit in the Submit Tool. Nothing is submitted yet.

SYNCING, REVERTING AND RESOLVING CONFLICTS
- Sync, Revert, Delete, ResolveMine, ResolveTheirs, SwitchBranch and
  MergeBranch reload the loaded packages they change, including the
  open level.
- Sync, ResolveMine, ResolveTheirs, SwitchBranch and MergeBranch raise,
  without changing anything, when a package they change has unsaved
  changes: save or revert it first. Revert and Delete discard unsaved
  changes.
- RevertUnchanged releases the checkout of files that are not modified,
  so other users can check them out. It does not change files on disk.
- For a conflicted mergeable file, such as a text or Verse file, remove
  the conflict markers, save it, then call Resolve. For other files,
  ResolveMine keeps the local version and ResolveTheirs takes the
  incoming one, discarding local changes. On Lore, call ResolveComplete
  once every conflicted file is resolved; Perforce does not support it.

BRANCHES
- Providers with branches, such as Lore, support these functions. They
  take a branch name or id, as listed by ListBranches. QueryBranch gives
  the details of a branch; empty means the current one.
- CreateBranch branches off the current branch without changing local
  files. SwitchBranch moves the workspace to the head of another branch.
- MergeBranch merges the head of another branch into the current one.
  Files changed on both branches may become conflicted: resolve them
  before submitting.
- PushBranch pushes a branch to the server. With an empty Repository,
  Lore pushes every repository of the workspace.
- DeleteBranch deletes a branch for every user; RestoreBranch brings it
  back.
- RestoreAsLatest makes the synced revision the latest of the current
  branch again, by submitting a new revision with its content.

REVISIONS AND HISTORY
- Revision identifiers are opaque: changelist numbers on Perforce,
  revision ids on Lore. Pass them back as they are; don't parse or
  compare them yourself.
- ListSubmittedChangelists pages through submitted revisions.
  QueryChangelistDetails gives the description, author and date of one.
- QueryWorkspaceRevision gives the synced revision. QueryRevisionOrder
  tells which of two revisions is older. QueryChangedFiles lists the
  files changed between two revisions; a move shows as a delete and an
  add.
- QueryHistory lists the revisions of any file. Download writes a
  revision of a file to a local path without changing the workspace.
- QueryFileLocations gives the server path of files.

ACTOR HISTORY IN OFPA LEVELS
- In One File Per Actor levels, each actor is stored as its own asset
  and has its own independent source-control history. The scene toolset
  provides the lookup from a live actor to its asset path; pass that
  path to the source-control tools.
- For non-OFPA actors, only the containing level package has history.

LOADING PRIOR REVISIONS
- LoadAssetRevision loads a revision listed by ListAssetRevisions.
  LoadAssetFromFile loads a .uasset or .umap file from disk. Both
  return the object path of the asset inside a temporary package, not
  a content path: pass it to load_object. Treat the asset as read-only.
- The temporary package lives only until garbage collection runs. Do
  the load and any work that uses the loaded object in a single
  execute_python script.
