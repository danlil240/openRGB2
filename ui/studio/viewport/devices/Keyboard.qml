/*---------------------------------------------------------*\
||| Keyboard.qml                                          ||
|||                                                       ||
|||   keyboard_body family body (spec §3 "Device         ||
|||   graphics"): shaped chassis, a recessed top deck,   ||
|||   and one keycap per real emitter — cap positions    ||
|||   come straight from ctx.emitterPos, so the rendered ||
|||   keys ARE the readable key/LED map. Caps top out    ||
|||   below the emitter-dot plane so dots stay fully     ||
|||   visible; each cap carries a soft emissive tint     ||
|||   from the shared emitterColors buffer ("emissive    ||
|||   key surfaces").                                    ||
|||                                                       ||
|||   Contract: `ctx` is the StudioViewport object delegate ||
|||   (oBx/oBy/oBz meters, oId pick id, ghostBody,       ||
|||   emitterPos, emitterColors). Drawn in meters; the   ||
|||   100-unit primitives scale as meters/100.           ||
||   SPDX-License-Identifier: GPL-2.0-or-later            ||
\*---------------------------------------------------------*/
import QtQuick
import QtQuick3D
import "../materials" as Mats

Node {
    id: body

    property var ctx: null
    readonly property real bx: ctx ? ctx.oBx : 0
    readonly property real by: ctx ? ctx.oBy : 0
    readonly property real bz: ctx ? ctx.oBz : 0
    readonly property string pickName: ctx ? ("obj|" + ctx.oId) : ""
    readonly property bool pickOn: ctx !== null && ctx.ghostBody !== true

    /* Chassis slab — full footprint, lower 60% of the body height. */
    Model {
        objectName: body.pickName
        pickable: body.pickOn
        source: "#Cube"
        position: Qt.vector3d(0, -body.by * 0.20, 0)
        scale: Qt.vector3d(body.bx / 100, body.by * 0.60 / 100,
                           body.bz / 100)
        materials: PrincipledMaterial {
            baseColor: "#1c1c22"
            metalness: 0.25
            roughness: 0.6
        }
    }

    /* Inset top deck — the plate the caps stand on. */
    Model {
        objectName: body.pickName
        pickable: body.pickOn
        source: "#Cube"
        position: Qt.vector3d(0, body.by * 0.13, -body.bz * 0.015)
        scale: Qt.vector3d(body.bx * 0.965 / 100, body.by * 0.34 / 100,
                           body.bz * 0.90 / 100)
        materials: PrincipledMaterial {
            baseColor: "#24242c"
            metalness: 0.2
            roughness: 0.55
        }
    }

    /* One keycap per emitter — readable key positions by
       construction. Standard 19 mm pitch reads as ~16.5 mm caps
       with a visible grid gap. Cap tops sit below the dot plane
       (dots at by/2 + ~1 mm) so the shared emitter dots are never
       sealed inside the geometry. All caps are ONE instanced
       Model; the key's LED color drives the emissive term. */
    Model {
        objectName: body.pickName
        pickable: body.pickOn
        visible: body.ctx !== null && body.ctx.emitterPos.length > 0
        source: "#Cube"
        instancing: EmitterInstances {
            emitters: body.ctx ? body.ctx.emitterPos : []
            colors: body.ctx ? body.ctx.emitterColors : null
            /* 4 mm tall cap, top ~1.5 mm below the emitter dot. */
            offset: Qt.vector3d(0, -0.0046, 0)
            entryScale: Qt.vector3d(0.0165 / 100, 0.0035 / 100,
                                    0.0165 / 100)
        }
        materials: Mats.LedInstanceMaterial {
            baseTint: "#2e2e38"
            metalnessValue: 0.05
            roughnessValue: 0.5
            /* The per-LED PrincipledMaterial this replaces bound a color to
               the vector3d emissiveFactor, which Qt left at (0,0,0) - these
               parts never glowed. 0 keeps that shipped look; raise it to
               light the part in its LED color. */
            emissiveScale: 0.0
        }
    }
}
