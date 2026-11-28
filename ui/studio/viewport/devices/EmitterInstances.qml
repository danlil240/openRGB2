/*---------------------------------------------------------*\
||| EmitterInstances.qml                                  ||
|||                                                       ||
|||   Instance table with one entry per real emitter, so  ||
|||   per-LED geometry (emitter dots, their pick targets, ||
|||   fan diffuser segments, keycaps, RAM/strip segments) ||
|||   draws as ONE instanced Model per device instead of  ||
|||   a Model + Material per LED. Every separate Model    ||
|||   carried its own per-pass render data (uniform       ||
|||   buffers, driver copies): a ~400-LED rig cost ~1,600 ||
|||   draw calls and ~300 MB per frame setup.             ||
|||                                                       ||
|||   emitters    [{i,x,y,z}] in the owner's LOCAL frame  ||
|||               (StudioViewport delegate emitterPos)    ||
|||   offset      added to every emitter position         ||
|||   entryScale  per-entry scale (#Cube/#Sphere units)   ||
|||   yawTangent  turn each entry tangent to its angle    ||
|||               about +Y (fan ring segments)            ||
|||   colors      emitterColors, indexed by emitter .i;   ||
|||               null keeps entries white (pick targets) ||
|||   dimmed      Qt.darker(c, 2.5) — unbound objects     ||
|||                                                       ||
|||   Entry k <-> emitters[k]; emitterAt(k) maps a pick's ||
|||   instanceIndex back to its emitter. Colors are       ||
|||   pushed per entry (recolor), so a preview tick costs ||
|||   one loop, not one binding per LED.                  ||
||   SPDX-License-Identifier: GPL-2.0-or-later            ||
\*---------------------------------------------------------*/
import QtQuick
import QtQuick3D

InstanceList {
    id: list

    property var emitters: []
    property vector3d offset: Qt.vector3d(0, 0, 0)
    property vector3d entryScale: Qt.vector3d(1, 1, 1)
    property bool yawTangent: false
    property var colors: null
    property bool dimmed: false

    /* Live entries, in emitter order. */
    property var entries: []

    /* Declared as a property value — InstanceList's default
       property is `instances`, so a bare child would be appended
       to the table. */
    property Component entryComponent: Component { InstanceListEntry {} }

    function emitterAt(k) {
        var es = emitters || []
        return (k >= 0 && k < es.length) ? es[k] : null
    }

    function colorFor(e) {
        if (colors === null || colors === undefined)
            return "white"
        var c = (e.i < colors.length) ? colors[e.i] : "#000000"
        return dimmed ? Qt.darker(c, 2.5) : c
    }

    function yawOf(e) {
        var a = Math.atan2(e.z, e.x) + Math.PI / 2
        return Qt.quaternion(Math.cos(a / 2), 0, Math.sin(a / 2), 0)
    }

    function rebuild() {
        var old = entries
        var next = []
        var es = emitters || []
        for (var k = 0; k < es.length; k++) {
            var e = es[k]
            var props = {
                position: Qt.vector3d(e.x + offset.x, e.y + offset.y,
                                      e.z + offset.z),
                scale: entryScale,
                color: colorFor(e)
            }
            if (yawTangent)
                props.rotation = yawOf(e)
            next.push(entryComponent.createObject(list, props))
        }
        entries = next
        instances = next
        for (var j = 0; j < old.length; j++)
            old[j].destroy()
    }

    function recolor() {
        var es = emitters || []
        for (var k = 0; k < entries.length && k < es.length; k++)
            entries[k].color = colorFor(es[k])
    }

    function rescale() {
        for (var k = 0; k < entries.length; k++)
            entries[k].scale = entryScale
    }

    onEmittersChanged: rebuild()
    onOffsetChanged: rebuild()
    onYawTangentChanged: rebuild()
    onEntryScaleChanged: rescale()
    onColorsChanged: recolor()
    onDimmedChanged: recolor()
    /* Initial property values don't fire change handlers. */
    Component.onCompleted: rebuild()
}
