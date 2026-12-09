# Menagerie runtime plan for tendons, muscles, and soft bodies

## Starting point

Menagerie steps the compiled MJCF in MuJoCo WASM. The live tendon overlay
reads the solver's wrap points after each step. In an authored muscle model,
MuJoCo evaluates the actuators at their current controls. [MuJoCo muscle model](https://mujoco.readthedocs.io/en/stable/modeling.html#muscles)

## Tendons and muscles

Physics mode includes a **Tendon actuation** panel for models with tendon
actuators. Search by actuator or tendon name, select one actuator, and its
spatial route is highlighted. The panel displays the current tendon length
and actuator force. Passive forces and other actuators can also contribute
to the total force carried by the tendon.

The slider follows the compiled control range, with a zero-to-one fallback
for muscles. Unlimited non-muscle actuators accept a numeric control.
Play the simulation to see muscle activation develop. Reset restores the
simulation's initial controls and activation state.

The **Muscle Arm** preset exercises two opposing actuators on a single elbow.
The browser regression compares the rendered tendon endpoints against the
rendered attachment markers before and after the elbow moves. Physics replaces
the rest-pose preview routes with the solver's current paths.

Follow-up work includes a tendon velocity readout and a small standalone
fixture for comparing passive spring behavior with muscle actuation.

## Soft bodies

The **Pinned Cloth** preset in Physics mode uses a 7 × 7 MJCF flex grid with
one pinned edge. The viewer builds an indexed Three.js surface from MuJoCo's
compiled triangles and updates its CPU position buffer and normals from
`data.flexvert_xpos`. The surface inherits the viewer's Z-up orientation.
[MuJoCo flex components](https://mujoco.readthedocs.io/en/stable/XMLreference.html#body-flexcomp)

The preset uses bending elasticity and an effective air viscosity tuned for
visible settling. The wind control sets MuJoCo's ambient air velocity along
the model's X axis. Dragging raycasts the cloth mesh and applies a capped
spring and damper force to the nearest movable vertex in the hit triangle.
Releasing the pointer clears the force.

The browser regression checks sag and reset, the wind response, and pointer
dragging while the pinned edge stays fixed.

The **Soft Block** preset uses 48 tetrahedra and renders only its 48 exterior
triangles. It shares the live vertex buffer updates and surface dragging
with the cloth. The browser regression checks for a change in the block's
shape during ground contact, restoration of its starting mesh on reset, and
dragging on the rendered shell.

## Follow-up

Use the existing fixed-step loop for the first release. Throttle telemetry
and move simulation to a worker if larger fixtures make the controls
unresponsive. Track USD deformable export and round-trip as a separate
milestone with topology, rest-shape and solver-property tests.
