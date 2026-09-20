# 0013: Drivable ground beyond lane corridors, as polygons in the pack

**Decision.** A scenario pack carries drivable polygons alongside the lane
graph: car parks, generic drivable areas and junction interiors, taken from
the nuPlan map's `carpark_areas`, `generic_drivable_areas` and
`intersections` layers and cropped to 120 m around the drive. A point is on
drivable ground if it lies inside a lane corridor or inside one of these
polygons, tested by even-odd ray casting against the rings the grid cell
indexes. Nothing routes through them: they are ground the car may occupy,
not lanes it can follow.

**Alternatives.** Lane corridors only, as before; nuPlan's `drivable_area`
raster tiles (32,214 of them, image tiles rather than geometry); polygons
with holes and full OGC semantics.

**Reason.** Las Vegas logs spend much of their time in pickup and dropoff
zones, which are not lanes. With lane corridors alone the map called 1.3% of
the *logged human drive* off-road, which is a statement about the map rather
than about anyone's driving, and the off-road metric inherited that error:
PDM measured 2.62% of ticks off-road on `nuplan-200`, against 1.00% once the
polygons are in the map, with the expert on drivable ground 98.7% of the
time before and 99.5% after. The raster tiles would have meant carrying
images and sampling them; the polygons are a few dozen rings per scenario
(about 20% larger packs) and answer the same question exactly. Holes exist
in the source data but not in the layers used here, so exterior rings are
enough; a ring with a hole would over-report drivable ground, which is why
the layers are named explicitly rather than taken wholesale.

**What would change it.** Maps whose drivable ground has real holes
(a planted island inside a car park), or a need to route through open
ground rather than only to be allowed to stand on it; either turns the
polygons into a proper areal map with its own graph.
