AnimationCore
=============

AnimationCore is a layer 1 module: a game built without Engine can use it. It holds small,
self-contained bone data types and animation math.

What belongs here
-----------------
- Bone data that meshes, skinning and mesh builds share: bone indices, bone weights and the GPU
  skinning limits.
- Math that works on plain transforms, vectors and arrays: IK solvers, constraints, angular limits
  and transform types.
- Node hierarchies and the data source registry that this kind of code uses to find its input.

What does not belong here
-------------------------
- Anything that needs Engine or another module above layer 1: skeleton and animation assets,
  animation graphs, components, actors, worlds.
- Rendering code and mesh buffers. Those go in RenderAssets.
- Editor, cook and build code.

Dependencies
------------
Keep them minimal. The module depends only on Core and CoreUObject. GeometryCore,
SkeletalMeshDescription and RenderAssets build on it, so a dependency added here reaches all of
them. A new one must itself be a layer 1 module, and code that needs more than that belongs in a
higher module. Don't add include paths to higher modules either.
