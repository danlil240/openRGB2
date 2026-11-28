/*---------------------------------------------------------*\
||| LedInstanceMaterial.qml                               ||
|||                                                       ||
|||   Lit material for instanced per-LED geometry (fan    ||
|||   diffuser segments, keycaps, RAM/strip segments).    ||
|||   Same look as the per-LED PrincipledMaterial it      ||
|||   replaces — fixed base tint/opacity/roughness, the   ||
|||   emitter color as emissive — but the emissive color  ||
|||   comes from the instance table (INSTANCE_COLOR), so  ||
|||   every LED of a device shares one material and one   ||
|||   draw call. Pair with devices/EmitterInstances.qml.  ||
||   SPDX-License-Identifier: GPL-2.0-or-later            ||
\*---------------------------------------------------------*/
import QtQuick
import QtQuick3D

CustomMaterial {
    property color baseTint: "#e8e8f0"
    property real opacityValue: 1.0
    property real roughnessValue: 0.5
    property real metalnessValue: 0.0
    /* emissive = LED color * emissiveScale */
    property real emissiveScale: 0.5

    shadingMode: CustomMaterial.Shaded
    /* Qt.resolvedUrl pins the snippets to THIS file's folder — a
       bare string would resolve against the instantiating file
       (devices/), where the shaders don't live. */
    vertexShader: Qt.resolvedUrl("led_instance.vert")
    fragmentShader: Qt.resolvedUrl("led_instance.frag")
    sourceBlend: opacityValue < 1.0 ? CustomMaterial.SrcAlpha
                                    : CustomMaterial.NoBlend
    destinationBlend: opacityValue < 1.0 ? CustomMaterial.OneMinusSrcAlpha
                                         : CustomMaterial.NoBlend
}
