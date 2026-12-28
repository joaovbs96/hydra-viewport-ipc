# An OpenUSD bug: edits below a Material do not arrive

A value changes on an input of a NodeGraph, or on a node inside a NodeGraph. UsdShade resolves the new value, and `UsdImagingSceneIndex` sends a `PrimsDirtied` notice. But the material network that the scene index returns keeps the old value, so no renderer sees the edit. An edit of an input of the Material prim itself arrives.

`nodegraph_repro nodegraph_interface_input.usda` shows it, without a renderer or a window. The host's build makes the program; it needs only OpenUSD. The exit code is 0 when the new value arrives and 1 when it does not, as with OpenUSD 26.08 and 26.11:

```
before:
  |material||nodes|NG/Inner|parameters|in1|value = (0.8, 0.8, 0.8)
  |material|__all|nodes|NG/Inner|parameters|in1|value = (0.8, 0.8, 0.8)
  dirtied /Mat: material//nodes/NG material//terminals/surface material/__all/nodes/NG
  dirtied /Mat: material//nodes/NG material//terminals/surface material/__all/nodes/NG
after the edit to (0.9, 0.1, 0.1):
  |material||nodes|NG/Inner|parameters|in1|value = (0.8, 0.8, 0.8)
  |material|__all|nodes|NG/Inner|parameters|in1|value = (0.8, 0.8, 0.8)
the old value stays
```

## Cause

- `UsdImagingMaterialAdapter::InvalidateImagingSubprimFromDescendent` names the edited prim in the notice (`material//nodes/NG`). The nodes of a NodeGraph have their path below the material as their name (`NG/Inner`), so the notice names no node of the network.
- `HdsiLocatorCachingSceneIndex` drops only the cached values that a notice names. The values of `NG/Inner` stay.

For an edit in a NodeGraph, the notice could name the whole material (`HdMaterialSchema::GetDefaultLocator()`), as `InvalidateImagingSubprim` does for an edit of the Material prim itself.

## What the host does

`HydraHost::TouchEditedMaterials` sets custom data on the outputs of every Material that has an edit below it, in a session layer of its own. OpenUSD announces that change for the whole material, which drops the cached values. No renderer reads this custom data. The function can go when `nodegraph_repro` ends with exit code 0.
