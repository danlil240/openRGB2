/*---------------------------------------------------------*\
||| Strip.qml                                             ||
|||                                                       ||
|||   strip family body (spec §3) — used for gpu_logo    ||
|||   and any narrow LED-bar device whose emitters ARE   ||
|||   the geometry: a translucent diffuser bar sized to  ||
|||   the emitter span, with one emissive lens segment   ||
|||   per real emitter. bx/by/bz can be zero for these   ||
|||   tags, so the bar derives its length from           ||
|||   ctx.emitterPos and falls back to a 60 mm default.  ||
|||                                                       ||
|||   `ctx` = StudioViewport object delegate.               ||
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

    /* Emitter span along X/Z — the bar hugs the LED line. */
    readonly property var span: {
        var es = ctx ? ctx.emitterPos : []
        var lo = Qt.vector3d(0, 0, 0), hi = Qt.vector3d(0, 0, 0)
        for (var i = 0; i < es.length; i++) {
            var e = es[i]
            if (i === 0) { lo = Qt.vector3d(e.x, e.y, e.z)
                           hi = lo }
            lo = Qt.vector3d(Math.min(lo.x, e.x), Math.min(lo.y, e.y),
                             Math.min(lo.z, e.z))
            hi = Qt.vector3d(Math.max(hi.x, e.x), Math.max(hi.y, e.y),
                             Math.max(hi.z, e.z))
        }
        return { "lo": lo, "hi": hi }
    }
    readonly property real lenX: Math.max(span.hi.x - span.lo.x, 0.01)
    readonly property real lenZ: Math.max(span.hi.z - span.lo.z, 0.01)
    readonly property real midY: (span.hi.y + span.lo.y) / 2
    readonly property real midX: (span.hi.x + span.lo.x) / 2
    readonly property real midZ: (span.hi.z + span.lo.z) / 2
    readonly property bool xMajor: lenX >= lenZ

    /* Diffuser bar — long axis along the emitter span. */
    Model {
        objectName: body.pickName
        pickable: body.pickOn
        source: "#Cube"
        position: Qt.vector3d(body.midX, body.midY - 0.0025,
                              body.midZ)
        scale: body.xMajor
               ? Qt.vector3d((body.lenX + 0.012) / 100, 0.0035 / 100,
                             Math.max(body.lenZ * 0.6, 0.005) / 100)
               : Qt.vector3d(Math.max(body.lenX * 0.6, 0.005) / 100,
                             0.0035 / 100, (body.lenZ + 0.012) / 100)
        materials: PrincipledMaterial {
            baseColor: "#dcdce8"
            opacity: 0.4
            roughness: 0.25
        }
    }

    /* Per-emitter lens segments riding the bar — one instanced
       Model; the LED color drives the emissive term. */
    Model {
        objectName: "stripSegments"
        visible: body.ctx !== null && body.ctx.emitterPos.length > 0
        source: "#Cube"
        instancing: EmitterInstances {
            emitters: body.ctx ? body.ctx.emitterPos : []
            colors: body.ctx ? body.ctx.emitterColors : null
            offset: Qt.vector3d(0, -0.0018, 0)
            entryScale: Qt.vector3d(0.012 / 100, 0.0025 / 100,
                                    0.012 / 100)
        }
        materials: Mats.LedInstanceMaterial {
            baseTint: "#e8e8f0"
            opacityValue: 0.5
            roughnessValue: 0.3
            /* The per-LED PrincipledMaterial this replaces bound a color to
               the vector3d emissiveFactor, which Qt left at (0,0,0) - these
               parts never glowed. 0 keeps that shipped look; raise it to
               light the part in its LED color. */
            emissiveScale: 0.0
        }
    }
}
