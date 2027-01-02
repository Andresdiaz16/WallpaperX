// SPDX-License-Identifier: GPL-3.0-or-later

// What a scene's scripts find around them, written from Wallpaper Engine's published script reference, and
// the running of them. Evaluated once in the scripts' process (script_host.cpp), as a function given:
//
//   native.load(script, source)      the module's exports; on failure as call()
//   native.call(script, fn, value)   fn(value), within a script's limits. On failure native.failed is the
//                                    reason, and native.ranAway whether it was the time limit
//   native.change(field, ...value)   a field's value, into this turn's answer, or none for one that is the scene's again;
//                                    false when the answer holds no more
//   native.run(id, playing, from, at, rate, once)  how something plays (Playback, we_compat/playback.h), into the answer as change() does
//   native.particles(id, playing, clears, asked)  whether a particle layer runs (ParticleRun, we_compat/particle_motion.h), as run() does
//   native.sounds(id, phase, starts)  what a sound layer is to do (SoundRun, we_compat/scene_values.h), as run() does
//   native.bone(layer, bone, inScene, place)  where a puppet's bone is this frame, twelve numbers; and
//   native.push(layer, bone, resets, by)  that its physics is reset; or else pushed, by six numbers, which a reset has as zeros (ScriptBones,
//                                    scene_scripts.h); both by places in the scene and the skeleton
//   native.playhead(length, fps, mode, stepped, playing, from, at, rate, seconds, once)
//                                    where that then is, as the drawing has it: [frame, place, since, ended, ends, nextEnd] of a Playhead
//   native.note(kind, script, text)  for the daemon's log: kind as ScriptNote::Kind, script -1 for none
//   native.watched(object, writes)   an empty object that notes each member read, and with `writes` each one written, that neither
//                                    it nor what inherits from it has, as asked for of a ScriptObject (script_protocol.h)
//   native.isA(prototype, object)    what inherits from it is asked as that ScriptObject instead
//   native.lacks(object, name, script)  notes such a member by hand, of an object watched or a ScriptObject; "()" ends one called.
//                                    script: for one that is not running
//   native.zoneOffset(zone, seconds) what the time zone of that name, in capitals or not, adds to UTC then, in seconds;
//                                    undefined for no such zone, null when none were loaded
//   native.numberOf(text)            the one finite number `text` is, as the daemon reads numbers, else undefined
//   native.levels(count, left, right, average)
//                                    this turn's sound in `count` bands, into the three Float32Arrays
//   native.store(location, name, text)  what localStorage holds there now by that name, undefined for nothing any more, into the
//                                    answer; the location as ScriptLocation numbers it
//   native.objects, native.notes     the numbers of ScriptObject and of ScriptNoteKind (script_protocol.h), by name
//   native.consoleLines              how many lines scripts may say to the console
//   native.storedBytes, native.storedNames  how much localStorage holds in each location: bytes of the values' text, and as
//                                    many of the names; and how many names
//   native.locale                    how the user's language writes dates: `name` as "de_AT", its words, and its
//                                    strftime formats of a date, a time and a 12-hour time
//
// and answering { turn, stop, modules, screenRead, pointerRead, storageFull }. It shares its realm with the scripts, as they do with each other,
// and they are not guarded from one another: they are one author's. What means harm is for the process to hold.

(function (native) {
    'use strict';

    // What is used here of the language, held from before any script runs, so that one replacing a global or a function of these
    // four does not reach in. What it does to the methods of every list or text does.
    const { create, getOwnPropertyDescriptors } = globalThis.Object;
    const held = (given) => create(null, getOwnPropertyDescriptors(given));
    const Object = held(globalThis.Object), Array = held(globalThis.Array), Math = held(globalThis.Math), JSON = held(globalThis.JSON);
    const { Boolean, Date, Error, Float32Array, Map, Number, RangeError, Set, String, Symbol } = globalThis;

    const NOTE = native.notes;
    const A = native.objects;
    // `members` as one object that is watched, each as it is written.
    const watched = (object, members) => Object.defineProperties(native.watched(object, true), Object.getOwnPropertyDescriptors(members));
    // Everything of a class. Its members are found before this is asked, so only one that is not there costs anything.
    const watchClass = (type, object, writes) => { Object.setPrototypeOf(type.prototype, native.watched(object, writes)); };
    // The classes of values built on `type`, and what is asked of the classes themselves. Only what is read: each component is
    // written when a value is made.
    const watchValues = (type, classes) => {
        const [[, object]] = classes;
        watchClass(type, object, false);
        Object.setPrototypeOf(type, Object.setPrototypeOf(native.watched(object, false), Object.getPrototypeOf(type)));
        for (const [each, its] of classes) {
            for (const one of [each, each.prototype]) native.isA(one, its);
        }
    };
    // A plain member, not noted as one written.
    const own = (object, name, value) => { Object.defineProperty(object, name, { configurable: true, enumerable: true, writable: true, value }); };
    // In a row, so that a script reading what another has not yet put into `shared` is not lost for it.
    const MAX_THROWS = 10;
    const RUNTIME_WRAP = 5 * 86400;
    // kSceneEnd (we_compat/scene_values.h), in seconds.
    const SCENE_END = 1e9;
    // PlayMode and kMaxPlaybackRate (we_compat/playback.h).
    const PLAYS_ONCE = 1, MIRRORS = 2;
    const MAX_RATE = 1000;
    // Of a video, whose every picture has to be decoded.
    const MAX_VIDEO_RATE = 16;
    // Of one video.
    const MAX_ENDED_CALLBACKS = 256;

    const DEG = Math.PI / 180;
    const EPSILON = 0.00001;

    // ---- vectors ------------------------------------------------------------------------------------------

    // On each vector class's prototype: its components' names.
    const AXES = Symbol('axes');

    // Written out: a component stored into a new value would be looked for in all it inherits from first.
    const each = (v, f) => {
        const kind = Object.getPrototypeOf(v);
        switch (v[AXES].length) {
        case 2: return { __proto__: kind, x: f(v.x, 'x'), y: f(v.y, 'y') };
        case 3: return { __proto__: kind, x: f(v.x, 'x'), y: f(v.y, 'y'), z: f(v.z, 'z') };
        default: return { __proto__: kind, x: f(v.x, 'x'), y: f(v.y, 'y'), z: f(v.z, 'z'), w: f(v.w, 'w') };
        }
    };
    // The component `a` of `other`, a number standing for every one; `missing` where it has none.
    const part = (other, a, missing) => (typeof other === 'number' ? other : other?.[a] ?? missing);
    const sum = (v, f) => {
        let out = 0;
        for (const a of v[AXES]) out += f(v[a], a);
        return out;
    };
    const smooth = (min, max, value) => {
        const t = Math.min(Math.max((value - min) / (max - min), 0), 1);
        return t * t * (3 - 2 * t);
    };

    class Vector {
        constructor(args) {
            const [first, ...rest] = args;
            const axes = this[AXES];
            if (args.length === 1 && typeof first === 'string') {
                const numbers = first.trim().split(/\s+/);
                axes.forEach((a, i) => { this[a] = Number(numbers[i]); });
            } else if (first !== null && typeof first === 'object') {
                let next = 0;
                for (const a of axes) this[a] = first[a] ?? rest[next++] ?? 0;
            } else if (args.length === 1) {
                for (const a of axes) this[a] = Number(first ?? 0);
            } else {
                axes.forEach((a, i) => { this[a] = Number(args[i] ?? 0); });
            }
        }
        length() { return Math.sqrt(this.lengthSqr()); }
        lengthSqr() { return sum(this, (c) => c * c); }
        distance(other) { return Math.sqrt(this.distanceSqr(other)); }
        distanceSqr(other) { return sum(this, (c, a) => (c - part(other, a, NaN)) ** 2); }
        normalize() { const length = this.length(); return each(this, (c) => c / length); }
        copy() { return each(this, (c) => c); }
        equals(other) { return other?.constructor === this.constructor && this[AXES].every((a) => Math.abs(this[a] - other[a]) < EPSILON); }
        isFinite() { return this[AXES].every((a) => Number.isFinite(this[a])); }
        negate() { return each(this, (c) => -c); }
        add(value) { return each(this, (c, a) => c + part(value, a, 0)); }
        subtract(value) { return each(this, (c, a) => c - part(value, a, 0)); }
        multiply(value) { return each(this, (c, a) => c * part(value, a, 1)); }
        divide(value) { return each(this, (c, a) => c / part(value, a, 1)); }
        dot(value) { return sum(this, (c, a) => c * part(value, a, NaN)); }
        reflect(normal) { const twice = 2 * this.dot(normal); return each(this, (c, a) => c - twice * normal[a]); }
        project(other) {
            const square = sum(this, (c, a) => other[a] * other[a]);
            const scale = square === 0 ? 0 : this.dot(other) / square;
            return each(this, (c, a) => (square === 0 ? 0 : other[a] * scale));
        }
        mix(other, amount) { return each(this, (c, a) => c + (other[a] - c) * part(amount, a, 0)); }
        min(value) { return each(this, (c, a) => Math.min(c, part(value, a, c))); }
        max(value) { return each(this, (c, a) => Math.max(c, part(value, a, c))); }
        clamp(min, max) { return this.max(min).min(max); }
        abs() { return each(this, Math.abs); }
        sign() { return each(this, Math.sign); }
        round() { return each(this, Math.round); }
        floor() { return each(this, Math.floor); }
        ceil() { return each(this, Math.ceil); }
        fract() { return each(this, (c) => c - Math.floor(c)); }
        mod(value) { return each(this, (c, a) => { const by = part(value, a, NaN); return c - by * Math.floor(c / by); }); }
        step(edge) { return each(this, (c, a) => (c < part(edge, a, NaN) ? 0 : 1)); }
        smoothStep(min, max) { return each(this, (c, a) => smooth(part(min, a, NaN), part(max, a, NaN), c)); }
        toString() { return this[AXES].map((a) => this[a]).join(' '); }
    }

    class Vec2 extends Vector {
        constructor(...args) { super(args); }
        perpendicular() { return new Vec2(this.y, -this.x); }
        angle() { return Math.atan2(this.y, this.x) / DEG; }
        angleBetween(other) { return Math.atan2(this.x * other.y - this.y * other.x, this.dot(other)) / DEG; }
        rotate(angle) {
            const c = Math.cos(angle * DEG), s = Math.sin(angle * DEG);
            return new Vec2(this.x * c - this.y * s, this.x * s + this.y * c);
        }
    }

    class Vec3 extends Vector {
        constructor(...args) { super(args); }
        static fromSpherical(r, theta, phi) {
            const flat = r * Math.sin(theta * DEG);
            return new Vec3(flat * Math.cos(phi * DEG), r * Math.cos(theta * DEG), flat * Math.sin(phi * DEG));
        }
        toSpherical() {
            const r = this.length();
            if (r === 0) return new Vec3();
            return new Vec3(r, Math.acos(Math.min(Math.max(this.y / r, -1), 1)) / DEG, Math.atan2(this.z, this.x) / DEG);
        }
        refract(normal, eta) {
            const along = this.dot(normal);
            const k = 1 - eta * eta * (1 - along * along);
            if (k < 0) return new Vec3();
            return each(this, (c, a) => eta * c - (eta * along + Math.sqrt(k)) * normal[a]);
        }
        angleBetween(value) {
            const lengths = this.length() * Math.hypot(value.x, value.y, value.z);
            return lengths === 0 ? 0 : Math.acos(Math.min(Math.max(this.dot(value) / lengths, -1), 1)) / DEG;
        }
        cross(v) { return new Vec3(this.y * v.z - this.z * v.y, this.z * v.x - this.x * v.z, this.x * v.y - this.y * v.x); }
    }

    class Vec4 extends Vector {
        constructor(...args) { super(args); }
    }

    Vec2.prototype[AXES] = ['x', 'y'];
    Vec3.prototype[AXES] = ['x', 'y', 'z'];
    Vec4.prototype[AXES] = ['x', 'y', 'z', 'w'];
    const VECTORS = [null, null, Vec2, Vec3, Vec4];
    watchValues(Vector, [Vec2, Vec3, Vec4].map((type, i) => [type, [A.vec2, A.vec3, A.vec4][i]]));

    // ---- matrices, column by column -----------------------------------------------------------------------

    const SIDE = Symbol('side');
    const APPLY = Symbol('apply');
    const COLUMN = Symbol('column');
    const PLACES = ['x', 'y', 'z', 'w'];

    // What is left of the square `m` without one column and one row.
    const without = (m, side, column, row) => m.filter((_, i) => Math.floor(i / side) !== column && i % side !== row);
    const determinantOf = (m, side) => {
        if (side === 1) return m[0];
        let out = 0;
        for (let c = 0; c < side; ++c) out += (c % 2 ? -1 : 1) * m[c * side] * determinantOf(without(m, side, c, 0), side - 1);
        return out;
    };

    class Matrix {
        constructor(value) {
            const side = this[SIDE];
            const numbers = typeof value === 'string' ? value.trim().split(/\s+/).map(Number) : value instanceof Matrix ? value.m : value;
            this.m = Array.isArray(numbers) && numbers.length === side * side
                ? numbers.slice() : Array.from({ length: side * side }, (_, i) => (i % (side + 1) === 0 ? 1 : 0));
        }
        static identity() { return new this(); }
        add(other) { return new this.constructor(this.m.map((n, i) => n + other.m[i])); }
        subtract(other) { return new this.constructor(this.m.map((n, i) => n - other.m[i])); }
        multiply(value) {
            const side = this[SIDE];
            if (typeof value === 'number') return new this.constructor(this.m.map((n) => n * value));
            if (value?.constructor === this.constructor) {
                return new this.constructor(this.m.map((_, i) => {
                    let out = 0;
                    for (let k = 0; k < side; ++k) out += this.m[k * side + (i % side)] * value.m[Math.floor(i / side) * side + k];
                    return out;
                }));
            }
            return value instanceof VECTORS[side] ? this[APPLY](value, 0) : undefined;
        }
        // `v` transformed; the component it has no place for, if any, counts as `last`.
        [APPLY](v, last) {
            const side = this[SIDE];
            const out = new v.constructor();
            v[AXES].forEach((a, row) => {
                for (let c = 0; c < side; ++c) out[a] += this.m[c * side + row] * (v[PLACES[c]] ?? last);
            });
            return out;
        }
        transformPoint(v) { return this[APPLY](new VECTORS[this[SIDE] - 1](v), 1); }
        transformDirection(v) { return this[APPLY](new VECTORS[this[SIDE] - 1](v), 0); }
        transpose() { const side = this[SIDE]; return new this.constructor(this.m.map((_, i) => this.m[(i % side) * side + Math.floor(i / side)])); }
        determinant() { return determinantOf(this.m, this[SIDE]); }
        inverse() {
            const side = this[SIDE], by = this.determinant();
            return new this.constructor(this.m.map((_, i) => {
                const c = Math.floor(i / side), r = i % side;
                return (((c + r) % 2 ? -1 : 1) * determinantOf(without(this.m, side, r, c), side - 1)) / by;
            }));
        }
        copy() { return new this.constructor(this); }
        equals(other) { return other?.constructor === this.constructor && this.m.every((n, i) => Math.abs(n - other.m[i]) < EPSILON); }
        toString() { return this.m.join(' '); }
        right() { return this[COLUMN](0); }
        up() { return this[COLUMN](1); }
        forward() { return this[COLUMN](2); }
        [COLUMN](c) { const at = c * this[SIDE]; return new Vec3(this.m[at], this.m[at + 1], this.m[at + 2]); }
        translation(position) {
            const side = this[SIDE], at = side * (side - 1), Own = VECTORS[side - 1];
            if (!(position instanceof Own) && !(side === 4 && position instanceof Vec2)) return new Own(...this.m.slice(at, at + side - 1));
            for (let i = 0; i < side - 1; ++i) this.m[at + i] = position[PLACES[i]] ?? 0;
            return this;
        }
        static fromTranslation(v) { const out = new this(); out.translation(new VECTORS[out[SIDE] - 1](v)); return out; }
        static fromScale(v) {
            const out = new this(), side = out[SIDE];
            for (let i = 0; i < side - 1; ++i) out.m[i * (side + 1)] = part(v, PLACES[i], 1);
            return out;
        }
        translate(v) { return this.multiply(this.constructor.fromTranslation(v)); }
        rotate(angle, axis) { return this.multiply(this.constructor.fromRotation(angle, axis)); }
        scale(v) { return this.multiply(this.constructor.fromScale(v)); }
    }

    class Mat3 extends Matrix {
        static fromRotation(angle) {
            const c = Math.cos(angle * DEG), s = Math.sin(angle * DEG);
            return new Mat3([c, s, 0, -s, c, 0, 0, 0, 1]);
        }
        static fromBasis(right, up) { return new Mat3([right.x, right.y, 0, up.x, up.y, 0, 0, 0, 1]); }
        static fromMat4({ m }) { return new Mat3([m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]]); }
        static compose(translation, rotation, scale) { return Mat3.fromTranslation(translation).rotate(rotation).scale(scale); }
        angle() {
            const angle = Math.atan2(this.m[1], this.m[0]) / DEG + 90;
            return angle > 180 ? angle - 360 : angle;
        }
        decompose() {
            const { m } = this;
            const scale = new Vec2(Math.hypot(m[0], m[1]), Math.hypot(m[3], m[4]));
            if (m[0] * m[4] - m[1] * m[3] < 0) scale.x = -scale.x;
            return { translation: this.translation(), rotation: Math.atan2(m[1] / scale.x, m[0] / scale.x) / DEG, scale };
        }
    }

    class Mat4 extends Matrix {
        static fromRotation(angle, axis) {
            const { x, y, z } = new Vec3(axis).normalize();
            const c = Math.cos(angle * DEG), s = Math.sin(angle * DEG), t = 1 - c;
            return new Mat4([
                t * x * x + c, t * x * y + s * z, t * x * z - s * y, 0,
                t * x * y - s * z, t * y * y + c, t * y * z + s * x, 0,
                t * x * z + s * y, t * y * z - s * x, t * z * z + c, 0,
                0, 0, 0, 1]);
        }
        static fromEuler(x, y, z) {
            const angles = typeof x === 'object' ? x : { x, y, z };
            return Mat4.fromRotation(angles.z, { x: 0, y: 0, z: 1 })
                .rotate(angles.y, { x: 0, y: 1, z: 0 }).rotate(angles.x, { x: 1, y: 0, z: 0 });
        }
        static fromBasis(right, up, forward) {
            return new Mat4([right.x, right.y, right.z, 0, up.x, up.y, up.z, 0, forward.x, forward.y, forward.z, 0, 0, 0, 0, 1]);
        }
        static lookAt(eye, center, up) {
            const at = new Vec3(eye);
            const back = at.subtract(center).normalize();
            const right = new Vec3(up).cross(back).normalize();
            return Mat4.fromBasis(right, back.cross(right), back).transpose().translate(at.negate());
        }
        static compose(translation, rotation, scale) {
            return Mat4.fromTranslation(translation).multiply(Mat4.fromEuler(rotation)).scale(scale);
        }
        extractEuler() {
            const right = this.right().normalize(), up = this.up().normalize(), forward = this.forward().normalize();
            return new Vec3(Math.atan2(up.z, forward.z), Math.asin(Math.min(Math.max(-right.z, -1), 1)), Math.atan2(right.y, right.x)).divide(DEG);
        }
        normalMatrix() { return Mat3.fromMat4(this).inverse().transpose(); }
        decompose() {
            const scale = new Vec3(this.right().length(), this.up().length(), this.forward().length());
            if (Mat3.fromMat4(this).determinant() < 0) scale.x = -scale.x;
            return { translation: this.translation(), rotation: this.scale(new Vec3(1).divide(scale)).extractEuler(), scale };
        }
    }

    Mat3.prototype[SIDE] = 3;
    Mat4.prototype[SIDE] = 4;
    watchValues(Matrix, [[Mat3, A.mat3], [Mat4, A.mat4]]);

    // ---- the modules scripts import -----------------------------------------------------------------------

    const modules = {
        WEMath: {
            deg2rad: DEG,
            rad2deg: 1 / DEG,
            smoothStep: smooth,
            mix: (a, b, value) => a + (b - a) * value,
        },
        WEVector: {
            angleVector2: (angle) => new Vec2(Math.cos(angle * DEG), Math.sin(angle * DEG)),
            vectorAngle2: (direction) => Math.atan2(direction.y, direction.x) / DEG,
        },
        WEColor: {
            rgb2hsv: ({ x, y, z }) => {
                const most = Math.max(x, y, z), range = most - Math.min(x, y, z);
                let hue = 0;
                if (range > 0) {
                    if (most === x) hue = ((y - z) / range + 6) % 6;
                    else if (most === y) hue = (z - x) / range + 2;
                    else hue = (x - y) / range + 4;
                }
                return new Vec3(hue / 6, most === 0 ? 0 : range / most, most);
            },
            hsv2rgb: ({ x, y, z }) => {
                const turn = (x - Math.floor(x)) * 6;
                const channel = (offset) => {
                    const k = (offset + turn) % 6;
                    return z - z * y * Math.max(0, Math.min(k, 4 - k, 1));
                };
                return new Vec3(channel(5), channel(3), channel(1));
            },
            normalizeColor: ({ x, y, z }) => new Vec3(x / 255, y / 255, z / 255),
            expandColor: ({ x, y, z }) => new Vec3(x * 255, y * 255, z * 255),
        },
    };

    // ---- what is running ----------------------------------------------------------------------------------

    // The script whose code runs now; null while none does.
    let current = null;
    // Its module is being evaluated: what the reference keeps from a script's top level is out of reach.
    let loading = false;
    let seconds = 0;
    let frametime = 0;
    let started = 0;
    let screen = new Vec2();
    let canvas = new Vec2();
    // By name; a colour as an array of three.
    const settings = Object.create(null);
    const scripts = [];
    // In the order of the scene, and what each stands for.
    const layers = [];
    const fields = [];
    // What plays, by the daemon's numbers.
    const runs = [];
    // The particle layers, by the daemon's numbers.
    const systems = [];
    // The sound layers, by the daemon's numbers.
    const sounds = [];
    // Written since the last answer.
    let dirty = [];
    // Into the next answer. Before what it changes is changed: a script stopped between the two must not leave a change unlisted.
    const list = (one) => {
        if (one.dirty || one.id < 0) return;
        dirty.push(one);
        one.dirty = true;
    };
    const timers = new Set();
    // What engine.animate() started.
    const tweens = new Set();
    const answer = {
        turn, stop, modules, screenRead: false, storageFull: false,
        // Some script that still runs has a cursor event, or has read input's pointer.
        get pointerRead() {
            return scripts.some((script) => !script.stopped &&
                (script.readsPointer || CURSOR_EVENTS.some((event) => typeof script.exports[event] === 'function')));
        },
    };
    // What registerAudioBuffers() gave, refilled at every turn: the script's own arrays, which it may have written into.
    const audio = [];
    const hear = ({ resolution, left, right, average }) => native.levels(resolution, left, right, average);

    let consoleLines = 0;
    // The member `name` of `object` does nothing, or not all it should.
    const lacks = (object, name) => native.lacks(object, name);
    // Every answer of a function that stands in for what is not done.
    const standIn = (object, name, answer) => { lacks(object, name); return answer; };
    const insideOnly = (what) => {
        if (loading) throw new Error(`${what} cannot be used at the top level of a script`);
    };

    // ---- fields: the values of the scene's objects --------------------------------------------------------

    // `type` is a ScriptType (script_protocol.h): 0 true or false, 1 a number, 2 to 4 a vector of that many, 5 text; the
    // daemon never changes it, nor sends a value of another. `value` is a primitive, or for a vector an array, so that no
    // script holds a reference into it. `id` is -1 for what the daemon does not draw.
    // `given`: the daemon draws it with a value from here, and is to be told when that changes.
    // `follows`: a setting or an animation of its own may change it, and `base` is what they make it now. `writer`: the
    // script whose value it has; null while it is the scene's, as it is again from any change of `base` on. `unset`: until
    // given a value it is drawn as the shader has it, which need not be this one. `beside`: a writer's value was set, and is
    // not what its init() or update() returned.
    class Field {
        constructor(id, name, type, value, follows = false, unset = false) {
            this.id = id;
            this.name = name;
            this.type = type;
            this.value = value;
            this.base = value;
            this.follows = follows;
            this.unset = unset;
            this.writer = null;
            this.beside = false;
            this.given = false;
            this.dirty = false;
            this.run = null;
            this.animation = null;
        }
        read() { return this.type >= 2 && this.type <= 4 ? new VECTORS[this.type](...this.value) : this.value; }
        // Keeps its value for anything that cannot be one of its kind.
        write(value, returned = false) {
            const next = this.converted(value);
            if (next === undefined) return;
            const same = Array.isArray(next) ? next.every((n, i) => n === this.value[i]) : next === this.value;
            if (same && (this.given || !this.unset)) {
                if (this.writer !== null) {
                    this.writer = current;
                    // One that only returns what it was handed leaves it a set one.
                    if (!returned) this.beside = true;
                    // The daemon is to know it was given again, beside what is done to its animation.
                    if (this.run !== null) list(this);
                }
                return;
            }
            this.value = next;
            this.writer = current;
            this.beside = !returned;
            list(this);
        }
        // The scene's again, with this value.
        follow(base) {
            this.base = this.value = base;
            this.writer = null;
            if (this.given) list(this);
        }
        // At a turn's end, whatever the order in it: a value set gives way to an animation that plays.
        giveWay() { if (this.writer !== null && this.beside && this.run.head().going) this.follow(this.base); }
        // This turn's answer holds how it is now; false when there was no room.
        answer() {
            const own = this.follows && this.writer === null;
            if (own ? this.given && !native.change(this.id) : !native.change(this.id, ...(Array.isArray(this.value) ? this.value : [this.value]))) return false;
            this.given = !own;
            this.dirty = false;
            return true;
        }
        converted(value) {
            if (value === undefined || value === null) return undefined;
            if (this.type === 0) return Boolean(value);
            if (this.type === 5) return String(value);
            if (this.type === 1) {
                const number = Number(value);
                return Number.isFinite(number) ? number : undefined;
            }
            let from = value;
            if (typeof from === 'string') from = from.trim().split(/\s+/).map(Number);
            const at = (i) => (Array.isArray(from) ? from[i] : typeof from === 'object' ? from[PLACES[i]] : Number(from));
            const next = this.value.map((held, i) => at(i) ?? held);
            return next.every((n) => typeof n === 'number' && Number.isFinite(n)) ? next : undefined;
        }
    }

    // ---- what plays: the scene's keyframe animations, sprite sheets and videos -------------------------------

    const between = (number, least, most) => Math.min(Math.max(number, least), most);

    // `playing`, `from`, `at`, `rate` and `once` are Playback's (we_compat/playback.h): where it is at any time follows from them,
    // here and in the drawing alike. That it has come to its end is nowhere recorded. `made`: those five as the scene itself has
    // them. `writer`: the script whose word on it stands; null while it is as the scene has it. A layer's picture has one for its
    // sprite sheet and one for its video whatever it shows (refit()), of length 0 while it shows none, so that what scripts took
    // hold of stays that layer's. `ends`: of a sheet, when each of its frames ends. `heard`: of a video, what is to
    // be called at its end, { script, callback } each, and `passed` how often it had come there since `at` when that was last looked at.
    // `alike`: the others that show the same video, which is played once for them all: what is said of one is said of each. `word`: when
    // that was said, among all that was; 0 for what no script has touched.
    let words = 0;
    class Run {
        constructor(id, { length, fps, mode, stepped, name, made, playing, from, at, rate, once, sheet, video }) {
            Object.assign(this, { id, length, fps, mode, stepped, name, made: [...made, false], playing, from, at, rate, once, video: video === true });
            this.ends = null;
            this.dirty = false;
            this.writer = null;
            this.heard = [];
            this.alike = [];
            this.word = 0;
            this.passed = this.video ? this.head().ends : 0;
            this.shown = video ? new VideoTexture(this) : sheet ? new TextureAnimation(this) : new Timeline(this);
        }
        head() {
            const [frame, place, since, ended, ends, nextEnd] = native.playhead(
                this.length, this.fps, this.mode, this.stepped, this.playing, this.from, this.at, this.rate, seconds, this.once);
            return { frame, place, since, going: this.playing && !ended, ended, ends, nextEnd };
        }
        // Another picture is shown there. INFERRED: it goes on from where it is, or begins where that is past its end or it had come to its
        // own; what no script has touched goes by the scene's time.
        refit(length, ends) {
            this.ends = ends;
            if (length === this.length) return;
            const { place, ended } = this.head(), { writer, word, made } = this;
            const touched = [this.playing, this.from, this.at, this.rate, this.once].some((value, i) => value !== made[i]);
            this.length = length;
            if (touched) this.set(this.playing, ended || place >= length ? 0 : place, seconds);
            this.writer = writer;
            this.word = word;
            if (this.video) this.passed = this.head().ends;
        }
        // As `one` is, from here on.
        like(one) {
            const { playing, from, at, rate, once, writer, word, passed } = one;
            if (playing !== this.playing || from !== this.from || at !== this.at || rate !== this.rate || once !== this.once) list(this);
            Object.assign(this, { playing, from, at, rate, once, writer, word, passed });
        }
        tellAlike() { for (const other of this.alike) other.like(this); }
        set(playing, from, at, rate = this.rate, once = this.once) {
            const when = playing ? at : 0;
            if (this.writer !== null) this.writer = current;
            if (playing !== this.playing || from !== this.from || when !== this.at || rate !== this.rate || once !== this.once) {
                list(this);
                this.writer = current;
                this.word = ++words;
                this.playing = playing;
                this.from = from;
                this.at = when;
                this.rate = rate;
                this.once = once;
                if (this.video) this.passed = this.head().ends;
            }
            this.tellAlike();
        }
        // Whether it came to its end since this was last asked, or was made to; and when it next does, Infinity for never.
        came() {
            const { ends } = this.head(), before = this.passed;
            this.passed = ends;
            return ends > before;
        }
        nextEnd() {
            const { ends, nextEnd } = this.head();
            return ends > this.passed ? seconds : nextEnd;
        }
        answer() {
            if (!native.run(this.id, this.playing, this.from, this.at, this.rate, this.once)) return false;
            this.dirty = false;
            return true;
        }
        play() {
            const { place, going, ended } = this.head();
            if (!going) this.set(true, ended ? (this.rate < 0 ? this.length : 0) : place, seconds);
        }
        pause() {
            const { place, going } = this.head();
            if (going) this.set(false, place, 0);
        }
        stop() { this.set(false, 0, 0); }
        // As the scene has it, none of its scripts having touched it.
        restore() {
            this.set(...this.made);
            this.writer = null;
            this.word = 0;
            this.tellAlike();
        }
        // One played to its end stays there, for play() to start again; a mirrored one on its way back, where each frame comes a
        // second time, goes on back.
        seek(to) {
            const { place: was, going } = this.head();
            const most = this.length, period = this.mode === MIRRORS ? 2 * most : most;
            const aim = was > most ? period - to : to;
            const place = this.mode === PLAYS_ONCE || this.once || !(most > 0) ? between(to, 0, most) : aim - period * Math.floor(aim / period);
            this.set(going, between(place, 0, period), seconds);
            // INFERRED: one that plays once and is sent to its end has come to it.
            if (going && this.once && place >= most) {
                this.passed = 0;
                this.tellAlike();
            }
        }
        // From its last step on, so that one whose rate is set at every frame still gets on.
        hurry(value) {
            const rate = this.video ? between(Number(value), 0, MAX_VIDEO_RATE) : between(Number(value), -MAX_RATE, MAX_RATE);
            if (Number.isNaN(rate) || rate === this.rate) return;
            const { place, since, going } = this.head();
            this.set(going, place, since, rate);
        }
    }

    // As the daemon has one of a picture that shows none; of its own number for a layer the daemon found no script to ask about.
    const STILL = { length: 0, fps: 1, mode: 0, stepped: false, name: '', made: [true, 0, 0, 1], playing: true, from: 0, at: 0, rate: 1, once: false };

    const PLAYS = 0, PAUSED = 1, STOPPED = 2;
    // From each emitter in one call: no more ever live in one system (kMaxLiveParticles, we_compat/particles.h).
    const MOST_ASKED = 16384;

    // A particle layer's systems, children with it. `clears` and `asked` are ParticleRun's; a stopped one is cleared and
    // stands at its beginning. `finished`: it came to its end by itself, as the daemon last told. `writer` as a Run's. `id` is
    // -1 for a layer the daemon does not have.
    class ParticleSystem {
        constructor(id, { playing, clears, asked }) {
            Object.assign(this, { id, phase: playing ? PLAYS : PAUSED, clears, asked, finished: false, dirty: false, writer: null });
        }
        set(phase, clears, asked) {
            if (this.writer !== null) this.writer = current;
            if (phase === this.phase && clears === this.clears && asked === this.asked) return;
            list(this);
            this.writer = current;
            // What begins anew is not over. Nothing else is asked of one that is (emit()).
            if (clears !== this.clears) this.finished = false;
            this.phase = phase;
            this.clears = clears;
            this.asked = asked;
        }
        answer() {
            if (!native.particles(this.id, this.phase === PLAYS, this.clears, this.asked)) return false;
            this.dirty = false;
            return true;
        }
        play() {
            if (this.finished) this.set(PLAYS, this.clears + 1, 0);
            else this.set(PLAYS, this.clears, this.asked);
        }
        pause() { if (this.phase === PLAYS) this.set(PAUSED, this.clears, this.asked); }
        stop() {
            const cleared = this.phase === STOPPED && this.asked === 0;
            this.set(STOPPED, cleared ? this.clears : this.clears + 1, 0);
        }
        // One that came to its end stands at its beginning with them, as after stop(), so that play() still begins it again.
        emit(count) {
            const whole = between(Math.trunc(Number(count)) || 0, 0, MOST_ASKED) || 1;
            if (this.finished) this.set(STOPPED, this.clears + 1, whole);
            else this.set(this.phase, this.clears, this.asked + whole);
        }
        isPlaying() { return this.phase === PLAYS && !this.finished; }
        // As the scene has it, none of its scripts having touched it.
        restore() { this.set(PLAYS, this.clears, this.asked); this.writer = null; }
    }

    // SoundStands (we_compat/scene_values.h).
    const SOUNDS = 0, WAITS = 1, ENDED = 2;

    // A sound layer. `phase` and `starts` are SoundRun's, `made` the phase the scene has it in, and `stands` what the daemon last told of the
    // sound begun last; a new one sounds until it tells otherwise. `writer` as a Run's; `id` is -1 for a layer the daemon does not have.
    class Sound {
        constructor(id, { phase, made, starts }) {
            Object.assign(this, { id, phase, made, starts, stands: SOUNDS, dirty: false, writer: null });
        }
        set(phase, starts) {
            if (this.writer !== null) this.writer = current;
            if (phase === this.phase && starts === this.starts) return;
            list(this);
            this.writer = current;
            if (starts !== this.starts) this.stands = SOUNDS;
            this.phase = phase;
            this.starts = starts;
        }
        answer() {
            if (!native.sounds(this.id, this.phase, this.starts)) return false;
            this.dirty = false;
            return true;
        }
        play(mode) {
            const over = this.phase === STOPPED || this.stands === ENDED;
            if (this.phase === PAUSED && !over) this.set(PLAYS, this.starts);
            else if (over || mode !== 'random') this.set(PLAYS, this.starts + 1);
        }
        pause() { if (this.phase === PLAYS && this.stands !== ENDED) this.set(PAUSED, this.starts); }
        stop() { this.set(STOPPED, this.starts); }
        // INFERRED: one that plays at random does not while it is silent between two.
        isPlaying() { return this.phase === PLAYS && this.stands === SOUNDS; }
        // As the scene has it, none of its scripts having touched it.
        restore() {
            if (this.phase !== this.made) this.set(this.made, this.starts + 1);
            this.writer = null;
        }
    }

    // What scripts hold of a Run, with what never changes of it.
    class Playing {
        #run;
        constructor(run, fixed) {
            this.#run = run;
            for (const [key, value] of Object.entries(fixed)) Object.defineProperty(this, key, { value, enumerable: true });
        }
        get rate() { return this.#run.rate; }
        set rate(value) { this.#run.hurry(value); }
        play() { this.#run.play(); }
        pause() { this.#run.pause(); }
        stop() { this.#run.stop(); }
        isPlaying() { return this.#run.head().going; }
    }

    // The reference's IAnimation.
    class Timeline extends Playing {
        #run;
        constructor(run) {
            super(run, { name: run.name, fps: run.fps, frameCount: run.length, duration: run.length / run.fps });
            this.#run = run;
        }
        getFrame() { return this.#run.head().frame; }
        setFrame(frame) { if (Number.isFinite(Number(frame))) this.#run.seek(Number(frame)); }
    }

    // One frame of a picture that is no sprite sheet or video, so that nothing scripts make of it is out of bounds.
    const STILL_LENGTH = 1 / 30, STILL_ENDS = [STILL_LENGTH];

    // The reference's ITextureAnimation. A sheet no script has touched goes by the scene's time alone, which is the state all
    // layers showing it share. A still picture stands on its one frame.
    class TextureAnimation extends Playing {
        #run;
        constructor(run) {
            super(run, {});
            this.#run = run;
        }
        get frameCount() { return (this.#run.ends ?? STILL_ENDS).length; }
        get duration() { return this.#run.length || STILL_LENGTH; }
        // As the drawing finds it (SceneRenderer::Uploaded::showing()).
        getFrame() {
            const ends = this.#run.ends ?? STILL_ENDS, { place } = this.#run.head();
            const at = ends.findIndex((end) => place < end);
            return at < 0 ? ends.length - 1 : at;
        }
        setFrame(frame) {
            const ends = this.#run.ends ?? STILL_ENDS, at = between(Math.floor(Number(frame)), 0, ends.length - 1);
            if (!Number.isNaN(at)) this.#run.seek(at === 0 ? 0 : ends[at - 1]);
        }
        join() { this.#run.set(true, 0, 0, 1); }
    }

    // The reference's IVideoTexture. INFERRED: the reference tells of no sharing, and layers that show one video share how it plays, the last
    // word of any of their scripts standing; that of a layer without one stands at its beginning, and never ends.
    class VideoTexture extends Playing {
        #run;
        constructor(run) {
            super(run, {});
            this.#run = run;
        }
        get duration() { return this.#run.length || STILL_LENGTH; }
        get loop() { return !this.#run.once; }
        set loop(value) {
            if (Boolean(value) === !this.#run.once) return;
            const { place, going } = this.#run.head();
            this.#run.set(going, place, seconds, this.#run.rate, !value);
        }
        getCurrentTime() { return this.#run.head().place; }
        setCurrentTime(time) { if (Number.isFinite(Number(time))) this.#run.seek(Number(time)); }
        addEndedCallback(callback) {
            const { heard } = this.#run;
            if (typeof callback !== 'function') return;
            if (heard.length >= MAX_ENDED_CALLBACKS) throw new Error(`more than ${MAX_ENDED_CALLBACKS} ended callbacks on one video`);
            // One that has come to its end unheard is not to tell of it now.
            if (heard.length === 0) this.#run.came();
            heard.push({ script: current, callback });
        }
    }

    watchClass(Playing, A.animation, true);
    native.isA(TextureAnimation.prototype, A.pictureAnimation);
    native.isA(VideoTexture.prototype, A.video);

    const FIELDS = Symbol('fields');
    const HOLD = Symbol('hold');
    // Everything of the scene a script can hold: layers, effects, materials and the like.
    class SceneItem {
        constructor(name) {
            Object.defineProperty(this, FIELDS, { value: new Map() });
            if (name !== undefined) own(this, 'name', name);
        }
        getAnimation(name) {
            if (name === undefined) return timelineOf(current && this[FIELDS].get(current.field.name) === current.field ? current.field : null);
            return animationNamed([...this[FIELDS].values()], name);
        }
        // Its member of the field's name is that field from now on.
        [HOLD](field) {
            this[FIELDS].set(field.name, field);
            Object.defineProperty(this, field.name, {
                configurable: true, enumerable: true, get: () => field.read(), set: (value) => field.write(value),
            });
        }
    }

    watchClass(SceneItem, A.layer, true);

    const timelineOf = (field) => field?.run?.shown ?? null;
    // By a name of its own, else by the property it moves.
    const animationNamed = (list, name) => timelineOf(list.find((field) => field.run && field.animation === name)
        ?? list.find((field) => field.run && field.name === name));

    // ---- what answers as playing and does not move: puppets' animations no run plays ----------------------

    class StillPlayback {
        #playing = true;
        #frame = 0;
        constructor(name = '', fixed = { fps: 30, frameCount: 1, duration: 1 / 30 }) {
            own(this, 'name', name);
            own(this, 'rate', 1);
            for (const [key, value] of Object.entries(fixed)) {
                Object.defineProperty(this, key, { value, enumerable: true });
            }
        }
        play() { this.#playing = true; }
        pause() { this.#playing = false; }
        stop() { this.#playing = false; this.#frame = 0; }
        isPlaying() { return this.#playing; }
        getFrame() { return this.#frame; }
        setFrame(frame) { this.#frame = Number(frame) || 0; }
        addEndedCallback() { lacks(this, 'addEndedCallback()'); }
        join() {}
        getCurrentTime() { return this.getFrame() / this.fps; }
        setCurrentTime(time) { this.setFrame((Number(time) || 0) * this.fps); }
        getAnimation() { return null; }
        requestTarget() { return standIn(this, 'requestTarget()', false); }
        getTarget() { return standIn(this, 'getTarget()', ''); }
        getState() { return standIn(this, 'getState()', ''); }
        getAvailableTargetRequests() { return standIn(this, 'getAvailableTargetRequests()', []); }
        setBlendParameter() { return standIn(this, 'setBlendParameter()', false); }
        resetBlendParameter() { return standIn(this, 'resetBlendParameter()', false); }
        resetBlendParameters() { return standIn(this, 'resetBlendParameters()', false); }
        getBlendParameter(name) { lacks(this, 'getBlendParameter()'); throw new Error(`no blend parameter ${name}`); }
    }
    watchClass(StillPlayback, A.video, true);

    // ---- the scene's objects ------------------------------------------------------------------------------

    class Material extends SceneItem {}
    native.isA(Material.prototype, A.material);

    class Effect extends SceneItem {
        constructor({ name, materials }) {
            super(name);
            Object.defineProperty(this, 'materials', { value: Array.from({ length: materials }, () => new Material()) });
        }
        // Materials are known here by their place alone, so a path gives the first.
        getMaterial(index) { return this.materials[typeof index === 'number' ? index : 0] ?? null; }
        getMaterialCount() { return this.materials.length; }
        // One of another type leaves the setting as it is.
        setMaterialProperty(name, value) {
            const type = typeof value === 'number' ? 1 : value?.[AXES]?.length;
            for (const material of this.materials) {
                const field = material[FIELDS].get(name);
                if (field?.type === type) field.write(value);
            }
            if (!this.materials.some((material) => material[FIELDS].has(name))) native.lacks(A.material, name);
        }
        executeMaterialFunction() { lacks(this, 'executeMaterialFunction()'); }
    }
    native.isA(Effect.prototype, A.effect);

    // The member `name` of `item`, which changes nothing yet, told as lacks() does when set to another value.
    const whenChanged = (item, name) => {
        const { get, set } = Object.getOwnPropertyDescriptor(item, name);
        const same = (was, next) => was === next || (typeof was?.equals === 'function' && was.equals(next));
        Object.defineProperty(item, name, { configurable: true, enumerable: true, get, set: (next) => { if (!same(get(), next)) lacks(item, name); set(next); } });
    };
    // One held here, `value` at first. A vector is handed out as a copy, as a field's is, so that one changed in place is a change.
    const unheard = (item, name, value) => {
        Object.defineProperty(item, name, {
            configurable: true, enumerable: true, get: () => (typeof value?.copy === 'function' ? value.copy() : value), set: (next) => { value = next; },
        });
        whenChanged(item, name);
    };

    const WORLD = Symbol('world');

    // kMaxScriptBoneNumber (script_protocol.h).
    const MOST_OF_BONE = 1e9;
    const bearable = (numbers) => numbers.every((n) => Math.abs(n) <= MOST_OF_BONE);
    const placed = (rows) => new Mat4([0, 3, 6, 9].flatMap((at, column) => [rows[at], rows[at + 1], rows[at + 2], column === 3 ? 1 : 0]));
    // The bones of an image layer's puppet, by index: as the daemon last told them, in the frame drawn last, with what scripts set of them in this one.
    class Skeleton {
        #layer;
        #middle;
        #told;
        // Where the bones' space lies in the scene, and the values of the layers that has it there: whatever moves one gives it another.
        #space = null;
        #by = [];
        // By bone: where a script set it, { inScene, place }.
        #sets = new Map();
        // What is asked of their physics, in the order of the calls: { bone, by }, `by` null for a reset. And by bone that one of them which a further
        // push adds to: none from before a reset of any, as that may reset it too.
        #asked = [];
        #pushed = new Map();
        // Each one's place in the scene, as far as it was asked for. None whose parent's was not, but for one set there.
        #scene = [];
        constructor(layer, place, middle, bones) {
            Object.assign(this, { place, names: bones.map(([name]) => name), parents: bones.map(([, parent]) => parent), boxes: bones.map(([, , , box]) => box) });
            this.#layer = layer;
            this.#middle = middle;
            this.#told = bones.map(([, , rows]) => rows);
        }
        stand(rows) {
            this.#told = rows;
            this.#scene = [];
        }
        // A frame: bones go back to their animation.
        begin() {
            if (this.#sets.size > 0) this.#scene = [];
            this.#sets.clear();
        }
        // -1 for none. INFERRED: of one without a name, its index as text too, as an event's hitBox has it.
        index(bone) {
            const named = typeof bone === 'string' && bone !== '' ? this.names.indexOf(bone) : -1;
            const index = named >= 0 || bone === '' ? named : typeof bone === 'string' || typeof bone === 'number' ? Number(bone) : -1;
            return Number.isInteger(index) && index >= 0 && index < this.names.length ? index : -1;
        }
        // Before #space or #scene is read: they hold while the layer stands.
        #follow() {
            const by = [];
            for (let at = this.#layer; at; at = at.getParent()) by.push(at.info.pin, ...['origin', 'angles', 'scale'].map((name) => at[FIELDS].get(name)?.value));
            if (this.#space !== null && by.every((value, i) => value === this.#by[i])) return;
            this.#by = by;
            this.#space = this.#layer[WORLD]().translate(new Vec3(...this.#middle, 0));
            this.#scene = [];
        }
        #above(bone) { return this.parents[bone] >= 0 ? this.#sceneOf(this.parents[bone]) : this.#space; }
        #sceneOf(bone) {
            const set = this.#sets.get(bone);
            return this.#scene[bone] ??= set?.inScene ? set.place : this.#above(bone).multiply(this.#localOf(bone));
        }
        #localOf(bone) {
            const set = this.#sets.get(bone);
            if (set === undefined) return placed(this.#told[bone]);
            return set.inScene ? this.#above(bone).inverse().multiply(set.place) : set.place;
        }
        scene(bone) {
            if (bone < 0) return new Mat4();
            this.#follow();
            return this.#sceneOf(bone);
        }
        local(bone) {
            if (bone < 0) return new Mat4();
            if (this.#sets.get(bone)?.inScene) this.#follow();
            return this.#localOf(bone);
        }
        // One that is no place, as a script makes by dividing by nothing, is not taken.
        set(bone, inScene, place) {
            if (bone < 0 || !(place instanceof Mat4) || !bearable(place.m)) return;
            this.#sets.set(bone, { inScene, place: place.copy() });
            delete this.#scene[bone];
            for (let i = bone + 1; i < this.parents.length; ++i) if (this.parents[i] >= 0 && this.#scene[this.parents[i]] === undefined) delete this.#scene[i];
        }
        // '' for all.
        #named(which) { return which === '' ? [...this.names.keys()] : [this.index(which)].filter((bone) => bone >= 0); }
        push(which, directional, angular) {
            const by = [directional, angular].flatMap((v, turns) => ['x', 'y', 'z'].map((a) => (Number(v?.[a]) || 0) * (turns ? DEG : 1)));
            for (const bone of this.#named(which)) {
                const so = this.#pushed.get(bone);
                const now = { bone, by: by.map((n, i) => n + (so?.by[i] ?? 0)) };
                if (!bearable(now.by)) continue;
                if (so) so.by = now.by;
                else this.#pushed.set(bone, this.#asked[this.#asked.push(now) - 1]);
            }
        }
        reset(which) {
            const bones = new Set(this.#named(which));
            this.#asked = this.#asked.filter(({ bone }) => !bones.has(bone));
            this.#pushed.clear();
            for (const bone of bones) this.#asked.push({ bone, by: null });
        }
        // Whether any is held, which the next frame has to say anew. What the answer has no room for is lost; and what is asked of a layer a script
        // made, whose place is none the daemon knows.
        answer() {
            const drawn = layers[this.place] === this.#layer;
            if (drawn) this.#tell();
            this.#asked = [];
            this.#pushed.clear();
            return drawn && this.#sets.size > 0;
        }
        #tell() {
            for (const bone of [...this.#sets.keys()].sort((a, b) => a - b)) {
                const { inScene, place } = this.#sets.get(bone);
                native.bone(this.place, bone, inScene, place.m.filter((_, i) => i % 4 !== 3));
            }
            for (const { bone, by } of this.#asked) if (by?.some((n) => n !== 0) ?? true) native.push(this.place, bone, by === null, by ?? [0, 0, 0, 0, 0, 0]);
        }
        // The bone whose box that point of the scene is seen in, whatever its depth, as an event names it; one seen edge on is in none.
        // INFERRED: of several the last, which is drawn over the others.
        at(point) {
            this.#follow();
            for (let bone = this.boxes.length - 1; bone >= 0; --bone) {
                if (this.boxes[bone] === null) continue;
                const [left, bottom, right, top] = this.boxes[bone];
                const { m } = this.#sceneOf(bone);
                const over = point.x - m[12], up = point.y - m[13], size = m[0] * m[5] - m[1] * m[4];
                const x = (over * m[5] - up * m[4]) / size, y = (up * m[0] - over * m[1]) / size;
                if (size !== 0 && x >= left && x <= right && y >= bottom && y <= top) return this.names[bone] || String(bone);
            }
            return undefined;
        }
    }
    const skeletons = [];

    class Layer extends SceneItem {
        constructor(info) {
            super(info.name);
            own(this, 'solid', info.solid !== false);
            unheard(this, 'perspective', false);
            unheard(this, 'copybackground', false);
            unheard(this, 'pathfollow', false);
            unheard(this, 'pathprogress', 0);
            unheard(this, 'pathalign', false);
            Object.defineProperty(this, 'info', { value: info });
        }
        getParent() { return layers[this.info.parent] ?? null; }
        getChildren() { return layers.filter((layer) => layer.getParent() === this); }
        setParent() { lacks(this, 'setParent()'); }
        rotateObjectSpace(angles) {
            this.angles = Mat4.fromEuler(this.angles).multiply(Mat4.fromEuler(new Vec3(angles).divide(DEG))).extractEuler();
        }
        // In the scene, as the last frame had the point it is pinned to, if it is, and everything else as it stands now.
        [WORLD]() {
            const own = Mat4.compose(this.origin, this.angles, this.scale), { pin } = this.info;
            return this.getParent()?.[WORLD]().multiply(pin ? pin.multiply(own) : own) ?? own;
        }
        // Its own place, not the attachment's.
        getAttachmentIndex() { return standIn(this, 'getAttachmentIndex()', -1); }
        getAttachmentMatrix() { return standIn(this, 'getAttachmentMatrix()', this[WORLD]()); }
        getAttachmentOrigin() { return standIn(this, 'getAttachmentOrigin()', this[WORLD]().translation()); }
        getAttachmentAngles() { return standIn(this, 'getAttachmentAngles()', this[WORLD]().extractEuler()); }
    }

    class EffectLayer extends Layer {
        constructor(info) {
            super(info);
            Object.defineProperty(this, 'effects', { value: info.effects.map((effect) => new Effect(effect)) });
        }
        get size() { return new Vec2(...(this.info.size ?? [0, 0])); }
        getEffect(name) { return (typeof name === 'number' ? this.effects[name] : this.effects.find((effect) => effect.name === name)) ?? null; }
        getEffectCount() { return this.effects.length; }
        transformAttachmentToTexture() { return standIn(this, 'transformAttachmentToTexture()', new Mat3()); }
    }

    class TextLayer extends EffectLayer {}
    native.isA(TextLayer.prototype, A.textLayer);

    class ImageLayer extends EffectLayer {
        constructor(info) {
            super(info);
            unheard(this, 'alignment', info.alignment);
            Object.defineProperty(this, 'skeleton', { value: info.bones ? new Skeleton(this, layers.length, info.middle, info.bones) : null });
            if (this.skeleton) skeletons.push(this.skeleton);
            Object.defineProperty(this, 'animationLayers', { value: info.animationLayers.map((layer) => new AnimationLayer(layer)) });
        }
        // That of a sheet there was no room for is a still picture's, which is told.
        getTextureAnimation() {
            if (this.info.sheetLeftOut) lacks(this, 'getTextureAnimation()');
            return (runs[this.info.run] ?? (this.info.still ??= new Run(-1, { ...STILL, sheet: true }))).shown;
        }
        // One that cannot be played is not drawn either, which is told.
        getVideoTexture() {
            if (this.info.videoLeftOut) lacks(this, 'getVideoTexture()');
            return (runs[this.info.video] ?? (this.info.stillVideo ??= new Run(-1, { ...STILL, video: true }))).shown;
        }
        getAnimationLayerCount() { return this.animationLayers.length; }
        getAnimationLayer(name) {
            return (typeof name === 'number' ? this.animationLayers[name] : this.animationLayers.find((layer) => layer.name === name)) ?? null;
        }
        createAnimationLayer(animation) { return standIn(this, 'createAnimationLayer()', animationLayerOf(animation)); }
        playSingleAnimation(animation) { return standIn(this, 'playSingleAnimation()', animationLayerOf(animation)); }
        destroyAnimationLayer() { return standIn(this, 'destroyAnimationLayer()', false); }
        // Of a layer without a puppet, and of a bone it does not have, as a bone that lies at the origin and does not move.
        getBoneCount() { return this.skeleton?.names.length ?? 0; }
        getBoneIndex(name) { return this.skeleton?.index(name) ?? -1; }
        getBoneParentIndex(bone) { return this.skeleton?.parents[this.skeleton.index(bone)] ?? -1; }
        getBoneTransform(bone) { return this.skeleton?.scene(this.skeleton.index(bone)).copy() ?? new Mat4(); }
        getLocalBoneTransform(bone) { return this.skeleton?.local(this.skeleton.index(bone)).copy() ?? new Mat4(); }
        // In radians, where a layer's are in degrees.
        getLocalBoneAngles(bone) { return this.getLocalBoneTransform(bone).extractEuler().multiply(DEG); }
        getLocalBoneOrigin(bone) { return this.getLocalBoneTransform(bone).translation(); }
        setBoneTransform(bone, transform) { this.skeleton?.set(this.skeleton.index(bone), true, transform); }
        setLocalBoneTransform(bone, transform) { this.skeleton?.set(this.skeleton.index(bone), false, transform); }
        setLocalBoneAngles(bone, angles) {
            const { translation, scale } = this.getLocalBoneTransform(bone).decompose();
            this.setLocalBoneTransform(bone, Mat4.compose(translation, new Vec3(angles).divide(DEG), scale));
        }
        setLocalBoneOrigin(bone, origin) { this.setLocalBoneTransform(bone, this.getLocalBoneTransform(bone).translation(new Vec3(origin))); }
        applyBonePhysicsImpulse(bone, directional, angular) { this.skeleton?.push(bone, directional, angular); }
        resetBonePhysicsSimulation(bone = '') { this.skeleton?.reset(bone); }
        getBlendShapeIndex() { return standIn(this, 'getBlendShapeIndex()', -1); }
        getBlendShapeWeight() { return standIn(this, 'getBlendShapeWeight()', 0); }
        setBlendShapeWeight() { lacks(this, 'setBlendShapeWeight()'); }
    }
    native.isA(ImageLayer.prototype, A.imageLayer);

    // A puppet's animation layer: one the daemon draws plays as its Run (`run`, a place in `runs`) says; any other stands.
    class AnimationLayer extends StillPlayback {
        #timeline;
        constructor({ name, run }) {
            const played = runs[run] ?? null;
            super(name, played ? { fps: played.fps, frameCount: played.length, duration: played.length / played.fps } : undefined);
            this.#timeline = played?.shown ?? null;
            unheard(this, 'blend', 1);
            Object.defineProperty(this, FIELDS, { value: new Map() });
            const timeline = this.#timeline;
            if (timeline) {
                Object.defineProperty(this, 'rate', {
                    configurable: true, enumerable: true, get: () => timeline.rate, set: (value) => { timeline.rate = value; },
                });
            } else {
                unheard(this, 'rate', 1);
            }
        }
        // What plays; without one, what only answers, `name` being asked of it.
        #played(name) {
            if (this.#timeline === null) lacks(this, name);
            return this.#timeline;
        }
        play() { const played = this.#played('play()'); if (played) played.play(); else super.play(); }
        pause() { const played = this.#played('pause()'); if (played) played.pause(); else super.pause(); }
        stop() { const played = this.#played('stop()'); if (played) played.stop(); else super.stop(); }
        isPlaying() { const played = this.#played('isPlaying()'); return played ? played.isPlaying() : super.isPlaying(); }
        getFrame() { const played = this.#played('getFrame()'); return played ? played.getFrame() : super.getFrame(); }
        setFrame(frame) { const played = this.#played('setFrame()'); if (played) played.setFrame(frame); else super.setFrame(frame); }
        getAnimation(name) { return SceneItem.prototype.getAnimation.call(this, name); }
        [HOLD](field) { SceneItem.prototype[HOLD].call(this, field); }
    }
    // One of a name only, which plays nothing.
    const animationLayerOf = (animation) => new AnimationLayer({ name: String(animation?.name ?? animation) });
    native.isA(AnimationLayer.prototype, A.animationLayer);

    class SoundLayer extends Layer {
        #sound;
        constructor(info) {
            super(info);
            this.#sound = sounds[info.sound] ?? new Sound(-1, { phase: info.made, made: info.made, starts: 0 });
            // Of one a script made. The daemon has a field for each of any other, which takes its place (build()).
            for (const [name, value] of [['volume', 1], ['playbackmode', 'loop'], ['mintime', 0], ['maxtime', 0]]) own(this, name, value);
        }
        isPlaying() { return this.#sound.isPlaying(); }
        play() { this.#sound.play(this.playbackmode); }
        pause() { this.#sound.pause(); }
        stop() { this.#sound.stop(); }
    }
    native.isA(SoundLayer.prototype, A.soundLayer);

    const CONTROL_POINTS = 8;
    // A particle layer's `instance`. The daemon has a field for each member it saw a script name, which takes the place of the
    // one here (build()).
    class ParticleInstance extends SceneItem {
        constructor() {
            super();
            for (const name of ['alpha', 'brightness', 'size', 'count', 'speed', 'lifetime', 'rate']) unheard(this, name, 1);
            unheard(this, 'colorn', new Vec3(1));
            for (let point = 0; point < CONTROL_POINTS; ++point) {
                unheard(this, `controlpoint${point}`, new Vec3());
                unheard(this, `controlpointangle${point}`, new Vec3());
            }
        }
    }
    native.isA(ParticleInstance.prototype, A.particleInstance);

    class ParticleLayer extends Layer {
        #system;
        constructor(info) {
            super(info);
            this.#system = systems[info.system] ?? new ParticleSystem(-1, { playing: true, clears: 0, asked: 0 });
            Object.defineProperty(this, 'instance', { value: new ParticleInstance(), enumerable: true });
        }
        play() { this.#system.play(); }
        pause() { this.#system.pause(); }
        stop() { this.#system.stop(); }
        isPlaying() { return this.#system.isPlaying(); }
        emitParticles(count) { this.#system.emit(count); }
    }
    native.isA(ParticleLayer.prototype, A.particleLayer);

    const KINDS = { image: ImageLayer, text: TextLayer, sound: SoundLayer, particle: ParticleLayer };

    // A layer a script makes: it answers as one, and is not drawn.
    const SOURCE = Symbol('source');
    // Whether it is written as an object with its value in it. By its own property: asking a vector for one it lacks counts as the wallpaper's doing.
    const wraps = (written) => typeof written === 'object' && written !== null && Object.hasOwn(written, 'value');
    const detached = (configuration) => {
        const given = configuration !== null && typeof configuration === 'object' ? configuration : {};
        const kind = Object.keys(KINDS).find((key) => given[key] !== undefined) ?? 'image';
        const info = given[SOURCE]?.info ?? { effects: [], animationLayers: [], kind };
        const initial = Object.entries(given).filter(([name]) => name !== 'name');
        // Neither its picture's run nor its animation layers' are the source's to play, nor are its particles or its sound.
        const animationLayers = info.animationLayers?.map(({ name }) => ({ name }));
        // Nothing plays its sound, so one that begins by itself is never over.
        const made = typeof given.startsilent === 'boolean' ? (given.startsilent ? STOPPED : PLAYS) : sounds[info.sound]?.made ?? info.made ?? PLAYS;
        const layer = new (KINDS[info.kind] ?? Layer)({ ...info, run: undefined, system: undefined, sound: undefined, made, animationLayers, initial, name: given.name ?? '', parent: -1 });
        const held = new Map([['origin', [0, 0, 0]], ['angles', [0, 0, 0]], ['scale', [1, 1, 1]], ['color', [1, 1, 1]],
            ['parallaxDepth', [1, 1]], ['visible', true], ['alpha', 1], ['brightness', 1], ['text', '']]);
        for (const field of given[SOURCE]?.[FIELDS].values() ?? []) held.set(field.name, field.read());
        for (const [name, value] of held) {
            const list = typeof value === 'object' ? PLACES.map((a, i) => value[a] ?? value[i]).filter((n) => n !== undefined) : null;
            const type = list ? list.length : typeof value === 'boolean' ? 0 : typeof value === 'number' ? 1 : 5;
            const field = new Field(-1, name, type, list ?? value);
            field.write(wraps(given[name]) ? given[name].value : given[name]);
            // Its keyframes too, played by themselves.
            const from = given[SOURCE]?.[FIELDS].get(name);
            if (from?.run) {
                const [playing, start, at, rate] = from.run.made;
                field.run = new Run(-1, { ...from.run, made: [playing, start, at, rate], playing, from: start, at, rate, once: false });
                field.animation = from.animation;
            }
            layer[HOLD](field);
        }
        return layer;
    };

    const find = (which) => {
        if (which instanceof Layer) return which;
        if (typeof which === 'number') return layers[which] ?? null;
        return layers.find((layer) => layer.name === which) ?? thisScene.getLayerByID(which);
    };

    const thisScene = new SceneItem();
    Object.setPrototypeOf(thisScene, {
        __proto__: SceneItem.prototype,
        getLayer: find,
        getLayerByID: (id) => layers.find((layer) => String(layer.info.id) === String(id)) ?? null,
        getLayerCount: () => layers.length,
        enumerateLayers: () => layers.slice(),
        getLayerIndex: (which) => layers.indexOf(find(which)),
        getAnimation(name) {
            if (name === undefined) return super.getAnimation();
            return animationNamed(fields, name);
        },
        createLayer: (configuration) => standIn(A.scene, 'createLayer()', detached(configuration)),
        duplicateLayer: (which) => {
            const layer = find(which);
            return layer ? standIn(A.scene, 'duplicateLayer()', detached(thisScene.getInitialLayerConfig(layer))) : null;
        },
        getInitialLayerConfig: (which) => {
            const layer = find(which);
            if (!layer) return null;
            const out = { name: layer.name, [SOURCE]: layer };
            for (const [name, written] of layer.info.initial) out[name] = wraps(written) ? { ...written } : written;
            return out;
        },
        destroyLayer: () => standIn(A.scene, 'destroyLayer()', false),
        sortLayer: () => standIn(A.scene, 'sortLayer()', false),
        getActiveCamera: () => standIn(A.scene, 'getActiveCamera()', null),
        setActiveCamera: () => standIn(A.scene, 'setActiveCamera()', false),
        getCameraTransforms: () => standIn(A.scene, 'getCameraTransforms()', { eye: new Vec3(0, 0, 1), center: new Vec3(), up: new Vec3(0, 1, 0), zoom: 1 }),
        setCameraTransforms: () => standIn(A.scene, 'setCameraTransforms()', false),
        createModelData: () => standIn(A.scene, 'createModelData()', null),
        destroyModelData: () => { lacks(A.scene, 'destroyModelData()'); },
    });
    native.isA(Object.getPrototypeOf(thisScene), A.scene);

    // ---- engine -------------------------------------------------------------------------------------------

    const shown = (value) => (Array.isArray(value) ? new Vec3(...value) : value);
    const userProperties = () => Object.fromEntries(Object.entries(settings).map(([name, value]) => [name, shown(value)]));
    const readScreen = (what) => {
        insideOnly(what);
        answer.screenRead = true;
        return screen;
    };

    const startTimer = (callback, delay, every) => {
        const timer = { script: current, callback, due: seconds + delay / 1000, every: every ? delay / 1000 : 0 };
        timers.add(timer);
        return () => { timers.delete(timer); };
    };

    const EASING = {
        linear: (t) => t,
        easein: (t) => t * t,
        easeout: (t) => t * (2 - t),
        easeinout: (t) => (t < 0.5 ? 2 * t * t : 1 - 2 * (1 - t) * (1 - t)),
    };
    const animate = (object, property, ...rest) => {
        insideOnly('engine.animate');
        const options = rest.pop();
        const read = typeof object === 'function' ? object : () => object[property];
        const write = typeof object === 'function' ? property : (value) => { object[property] = value; };
        const copy = (value) => (value !== null && typeof value === 'object' ? value.copy() : value);
        const from = copy(rest.length > 1 ? rest[0] : read());
        const to = rest[rest.length - 1];
        const length = options.seconds ?? options.milliseconds / 1000;
        if (!(length >= 0)) throw new Error('engine.animate needs seconds or milliseconds');
        const delay = Number(options.delayseconds ?? (options.delaymilliseconds ?? 0) / 1000) || 0;
        // One that would still be at its start when the scene ends never begins, and so has no frame asked for.
        const begin = length < SCENE_END ? seconds + delay : Infinity;
        const ease = EASING[options.easing] ?? EASING.linear;
        const end = (tween, callback) => {
            if (tweens.delete(tween)) callback?.();
        };
        const tween = {
            script: current, object, property, begin,
            step: () => {
                if (seconds < begin) return;
                const t = length === 0 ? 1 : Math.min((seconds - begin) / length, 1), eased = ease(t);
                write(typeof from === 'object' && from !== null ? from.mix(new from.constructor(to), eased) : from + (to - from) * eased);
                if (t >= 1) end(tween, options.onComplete);
            },
            cancel: () => end(tween, options.onCancelled),
        };
        const others = () => [...tweens].filter((other) => other.object === object && other.property === property);
        for (const other of others()) other.cancel();
        // And what being cancelled made them start. What that starts in turn goes unsaid, or one that starts itself again would never end.
        for (const other of others()) other.cancel();
        for (const other of others()) tweens.delete(other);
        tweens.add(tween);
        return tween.cancel;
    };

    const engine = watched(A.engine, {
        AUDIO_RESOLUTION_16: 16,
        AUDIO_RESOLUTION_32: 32,
        AUDIO_RESOLUTION_64: 64,
        get screenResolution() { return readScreen('engine.screenResolution').copy(); },
        get canvasSize() { insideOnly('engine.canvasSize'); return canvas.copy(); },
        get userProperties() { insideOnly('engine.userProperties'); return userProperties(); },
        get timeOfDay() {
            insideOnly('engine.timeOfDay');
            const now = new Date();
            return (now.getHours() * 3600 + now.getMinutes() * 60 + now.getSeconds() + now.getMilliseconds() / 1000) / 86400;
        },
        get frametime() { insideOnly('engine.frametime'); return frametime; },
        get runtime() { insideOnly('engine.runtime'); return (seconds - started) % RUNTIME_WRAP; },
        isDesktopDevice: () => true,
        isMobileDevice: () => false,
        isWallpaper: () => true,
        isScreensaver: () => false,
        isRunningInEditor: () => false,
        isPortrait: () => { const { x, y } = readScreen('engine.isPortrait'); return y > x; },
        isLandscape: () => { const { x, y } = readScreen('engine.isLandscape'); return x >= y; },
        openUserShortcut: () => standIn(A.engine, 'openUserShortcut()', false),
        registerAudioBuffers: (resolution) => {
            if (![16, 32, 64].includes(resolution)) throw new Error(`no audio buffers of ${resolution} bands`);
            const buffers = watched(A.audioBuffers, { left: new Float32Array(resolution), right: new Float32Array(resolution), average: new Float32Array(resolution) });
            // Only the top level's are filled: one asked for at each turn would be kept at each.
            if (!loading) {
                lacks(A.engine, 'registerAudioBuffers()');
                return buffers;
            }
            audio.push({ resolution, ...buffers });
            hear(audio[audio.length - 1]);
            return buffers;
        },
        registerAsset: (file) => ({ file: String(file), toString() { return this.file; } }),
        setTimeout: (callback, delay) => { insideOnly('engine.setTimeout'); return startTimer(callback, Math.max(Number(delay) || 0, 0), false); },
        setInterval: (callback, delay) => {
            insideOnly('engine.setInterval');
            return Number(delay) > 0 ? startTimer(callback, Number(delay), true) : null;
        },
        animate,
        isObjectValid: (object) => [SceneItem, StillPlayback, Playing].some((kind) => object instanceof kind),
    });

    // Where the pointer was last, which it is taken to stay at while away: { screen, world, shift, sides } as the daemon tells them
    // (aim()). Until it has been anywhere, the middle, where what follows it rests straight.
    let cursor = null;
    let cursorDown = false;
    // The script running reads the pointer: what answer.pointerRead is made of, with the cursor events.
    const readPointer = (what) => {
        insideOnly(what);
        if (current) current.readsPointer = true;
    };
    const input = watched(A.input, {
        get cursorWorldPosition() {
            readPointer('input.cursorWorldPosition');
            return cursor ? new Vec3(cursor.world.x, cursor.world.y, 0) : new Vec3(canvas.divide(2));
        },
        get cursorScreenPosition() {
            // The screen's size, whether or not it is what this gives.
            const size = readScreen('input.cursorScreenPosition');
            readPointer('input.cursorScreenPosition');
            return cursor ? cursor.screen.copy() : size.divide(2);
        },
        get cursorLeftDown() { readPointer('input.cursorLeftDown'); return cursorDown; },
    });

    // By name as { text, bytes, nameBytes }, and those bytes together. `kept`: it is there again after a restart. `changed`: by
    // name, whether the daemon held one, of each that has changed since the last answer.
    const newStore = () => ({ held: new Map(), bytes: 0, nameBytes: 0, kept: false, changed: new Map() });
    // As ScriptLocation numbers them.
    const stores = { __proto__: null, screen: newStore(), global: newStore() };
    const drop = (from, name) => {
        const was = from.held.get(name);
        if (was === undefined) return false;
        from.bytes -= was.bytes;
        from.nameBytes -= was.nameBytes;
        return from.held.delete(name);
    };
    const hold = (into, name, one) => {
        drop(into, name);
        into.held.set(name, one);
        into.bytes += one.bytes;
        into.nameBytes += one.nameBytes;
    };
    const wipe = (from) => { from.held.clear(); from.bytes = from.nameBytes = 0; };
    // Before it changes. One the daemon never held and that is gone again is not told.
    const changes = (from, name) => { if (!from.changed.has(name)) from.changed.set(name, from.held.has(name)); };
    const remove = (from, name) => {
        if (!from.held.has(name)) return false;
        changes(from, name);
        if (!from.changed.get(name)) from.changed.delete(name);
        return drop(from, name);
    };
    const utf8Bytes = (text) => {
        let bytes = text.length;
        // A character past U+FFFF is two units of the text and four bytes.
        for (const [character] of text.matchAll(/[^\x00-\x7f]/gu)) bytes += character > '\u07ff' ? 2 : 1;
        return bytes;
    };
    const store = (location) => {
        insideOnly('localStorage');
        return stores[location ?? 'screen'] ?? stores.screen;
    };
    // A file's, which anyone may have written into.
    const parsed = (text) => {
        try { return JSON.parse(text); } catch { return undefined; }
    };
    // As the daemon can hold it: whole characters.
    const nameOf = (key) => String(key).toWellFormed();
    const localStorage = watched(A.localStorage, {
        LOCATION_GLOBAL: 'global',
        LOCATION_SCREEN: 'screen',
        get: (key, location) => { const one = store(location).held.get(nameOf(key)); return one === undefined ? undefined : parsed(one.text); },
        set: (key, value, location) => {
            const into = store(location);
            if (!into.kept) lacks(A.localStorage, 'set()');
            const name = nameOf(key), text = JSON.stringify(value) ?? 'null', was = into.held.get(name);
            if (was?.text === text) return;
            const one = { text, bytes: utf8Bytes(text), nameBytes: was?.nameBytes ?? utf8Bytes(name) };
            const fits = into.bytes - (was?.bytes ?? 0) + one.bytes <= native.storedBytes &&
                (was !== undefined || (into.nameBytes + one.nameBytes <= native.storedBytes && into.held.size < native.storedNames));
            if (!fits) {
                answer.storageFull = true;
                throw new Error('localStorage is full');
            }
            changes(into, name);
            hold(into, name, one);
        },
        delete: (key, location) => remove(store(location), nameOf(key)),
        clear: (location) => {
            const from = store(location);
            for (const name of [...from.held.keys()]) remove(from, name);
            return true;
        },
    });
    // What the daemon holds, as far as it is not known here: at the start, and where another session of the wallpaper changed it.
    const tellStorage = (told) => {
        for (const [location, { kept, whole, values }] of Object.entries(told)) {
            const into = stores[location];
            into.kept = kept;
            if (whole) wipe(into);
            for (const [name, text] of values) hold(into, name, { text, bytes: utf8Bytes(text), nameBytes: utf8Bytes(name) });
        }
    };
    const answerStorage = () => {
        Object.values(stores).forEach(({ held, changed }, location) => {
            for (const name of changed.keys()) native.store(location, name, held.get(name)?.text);
            changed.clear();
        });
    };

    const say = (...args) => {
        if (consoleLines++ < native.consoleLines) native.note(NOTE.console, current ? current.index : -1, args.map(String).join(' '));
    };

    // ---- script properties --------------------------------------------------------------------------------

    // Whether the setting's `value` is the one `condition` names; undefined where the two cannot be compared. As
    // conditionHolds() (we_compat/scene_values.cpp), so that an option and a field bound alike agree.
    const holds = (value, condition) => {
        if (typeof value === 'string') return value === condition;
        if (typeof value === 'boolean' && (condition === 'true' || condition === 'false')) return value === (condition === 'true');
        const wanted = native.numberOf(condition);
        return (typeof value === 'boolean' || typeof value === 'number') && wanted !== undefined ? Number(value) === wanted : undefined;
    };
    // What `written`, a value of scene.json's "scriptproperties", is now.
    const bound = (written) => {
        if (written === null || typeof written !== 'object' || Array.isArray(written)) return written;
        const name = typeof written.user === 'object' ? written.user?.name : written.user;
        const value = name === undefined || name === null ? undefined : settings[name];
        if (value === undefined) return bound(written.value);
        const condition = written.user?.condition ?? null;
        return condition === null ? value : holds(value, String(condition)) ?? bound(written.value);
    };
    const createScriptProperties = () => {
        const given = current?.given ?? {};
        const values = {};
        const adder = (convert, fallback) => (option) => {
            let own;
            Object.defineProperty(values, option.name, {
                configurable: true, enumerable: true,
                get: () => convert(own ?? bound(given[option.name]) ?? option.value ?? fallback(option)),
                set: (value) => { own = value; },
            });
            return builder;
        };
        const builder = watched(A.scriptProperties, {
            addSlider: adder(Number, () => 0),
            addCheckbox: adder(Boolean, () => false),
            addText: adder(String, () => ''),
            addCombo: adder((value) => value, (option) => option.options?.[0]?.value),
            addColor: adder((value) => (Array.isArray(value) ? new Vec3(...value) : new Vec3(value)), () => new Vec3()),
            finish: () => values,
        });
        return builder;
    };

    // ---- dates in the user's language ---------------------------------------------------------------------

    // A date is written from a pattern: W the weekday, D the day, M the month (N its number), Y the year, and after each
    // its own text, then past a "|" what only joins it to the next. A date all in numbers follows the system's own format
    // whole; for one with its month in words the system has the words and no pattern, so those are here, by language. A
    // language not here has its parts in its own order with spaces.
    const WORDED = {
        ar: 'W، D M Y', be: 'W, D M Y г.|', bg: 'W, D M Y г.|', bs: 'W, D. M Y.|', ca: 'W, D M de Y', cs: 'W D. M Y',
        da: 'W D. M Y', de: 'W, D. M Y', el: 'W D M Y', es: 'W, D de M de Y', et: 'W, D. M Y', fi: 'W D. M Y',
        fil: 'W, M D, Y', fr: 'W D M Y', gl: 'W, D de M de Y', he: 'W, D בM Y', hr: 'W, D. M Y.|', hu: 'Y.| M D.|, W',
        id: 'W, D M Y', is: 'W, D. M Y', it: 'W D M Y', ja: 'Y年|N月|D日|W', ko: 'Y년| N월| D일| W', lt: 'Y m.| M D d.|, W',
        mk: 'W, D M Y', ms: 'W, D M Y', nb: 'W D. M Y', nl: 'W D M Y', nn: 'W D. M Y', pl: 'W, D M Y', pt: 'W, D de M de Y',
        ro: 'W, D M Y', ru: 'W, D M Y г.|', sk: 'W D. M Y', sl: 'W, D. M Y', sr: 'W, D. M Y.|', sv: 'W D M Y', th: 'W D M Y',
        tr: 'D M Y| W', uk: 'W, D M Y р.|', vi: 'W, D M, Y', zh: 'Y年|N月|D日|W',
    };
    // With the month short, where that is another: "15 de diciembre de 2026" is "15 dic 2026".
    const WORDED_SHORT = { es: 'W, D M Y' };
    // Those whose system has its months as a heading has them, with a capital that a whole date has not.
    const MONTHS_AS_HEADINGS = ['gl', 'vi'];
    // Those that write a time after a date with no comma between.
    const SPACED = ['cs', 'da', 'fi', 'fr', 'hu', 'ja', 'ko', 'sk', 'sv', 'tr', 'zh'];
    // [{ key, own, join }], in order.
    const patternOf = (text) => [...text.matchAll(/([WDMNY])([^WDMNY]*)/g)].map(([, key, after]) => {
        const at = after.indexOf('|');
        return at < 0 ? { key, own: '', join: after } : { key, own: after.slice(0, at), join: after.slice(at + 1) };
    });

    // Anything but ASCII's blanks, digits and marks.
    const LETTERS = /^[^\s\x21-\x40\x5b-\x60\x7b-\x7e]+/;

    // A strftime format as { before, parts: [{ kind, padded, after }] }.
    const formatOf = (format) => {
        const whole = format.replaceAll('%D', '%m/%d/%y').replaceAll('%F', '%Y-%m-%d').replaceAll('%r', '%I:%M:%S %p')
            .replaceAll('%T', '%H:%M:%S').replaceAll('%R', '%H:%M');
        const parts = [...whole.matchAll(/%([-_0^#EO]*)([A-Za-z])([^%]*)/g)]
            .map(([, flags, kind, after]) => ({ kind, padded: !flags.includes('-') && kind !== 'e', after }));
        return { before: whole.slice(0, Math.max(whole.indexOf('%'), 0)), parts };
    };
    const DATE_KINDS = { d: 'D', e: 'D', m: 'M', b: 'M', B: 'M', h: 'M', y: 'Y', Y: 'Y' };

    const languageOf = ({ name, date, clock, clock12, ...words }) => {
        const language = name.toLowerCase().split(/[-_.@]/)[0];
        const key = { no: 'nb', tl: 'fil' }[language] ?? language;
        const day = formatOf(date), time = formatOf(clock), half = formatOf(clock12).parts;
        const parts = day.parts.filter(({ kind }) => DATE_KINDS[kind]);
        // All in numbers, each with the letters that belong to it ("年") and what joins it to the next.
        const inNumbers = parts.length === 3 && !parts.some(({ kind }) => 'bBh'.includes(kind));
        const order = parts.length === 3 ? parts.map(({ kind }) => DATE_KINDS[kind]) : ['Y', 'M', 'D'];
        const separator = date.match(/%[de]([./-])/)?.[1] ?? '/';
        const numbers = order.map((of, i) => {
            const after = inNumbers ? parts[i].after : i < 2 ? separator : '';
            const own = after.match(LETTERS)?.[0] ?? '';
            return { key: of, own, join: after.slice(own.length), padded: inNumbers && parts[i].padded };
        });
        const ordered = { D: 'W, D M Y', M: 'W, M D, Y', Y: 'Y M D|, W' }[order[0]];
        const hours = time.parts.find(({ kind }) => 'HIkl'.includes(kind));
        const first = half.findIndex(({ kind }) => kind === 'p' || kind === 'P');
        const worded = key === 'en' ? (order[0] === 'D' ? 'W D M Y' : 'W, M D, Y') : WORDED[key] ?? ordered;
        const inDate = (months) => (MONTHS_AS_HEADINGS.includes(key) ? months.map((month) => month.toLowerCase()) : months);
        return {
            ...words, numbers,
            before: inNumbers ? day.before : '',
            worded: patternOf(worded),
            wordedShort: patternOf(WORDED_SHORT[key] ?? worded),
            months: inDate(words.months),
            shortMonths: inDate(words.shortMonths),
            // A month without a day, where the language has another word for that.
            monthsAlone: words.monthsAlone ?? words.months,
            shortMonthsAlone: words.shortMonthsAlone ?? words.shortMonths,
            join: SPACED.includes(key) ? ' ' : ', ',
            colon: /^[.:]$/.test(hours?.after) ? hours.after : ':',
            twelve: 'Il'.includes(hours?.kind ?? 'H') && words.halves[0] !== '',
            // What stands between the half of the day and the hour, where the half comes first.
            halfFirst: first === 0 && half.length > 1 && words.halves[0] !== '' ? half[0].after : null,
            halves: words.halves[0] === '' ? ENGLISH_WORDS.halves : words.halves,
        };
    };
    const ENGLISH_WORDS = {
        days: ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'],
        shortDays: ['Sun', 'Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat'],
        months: ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'],
        shortMonths: ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'],
        halves: ['AM', 'PM'],
    };
    // Each worked out when a script first writes a date.
    const once = (make) => { let made; return () => (made ??= make()); };
    const american = once(() => languageOf({ ...ENGLISH_WORDS, name: 'en_US', date: '%-m/%-d/%Y', clock: '%r', clock12: '%r' }));
    const british = once(() => languageOf({ ...ENGLISH_WORDS, name: 'en_GB', date: '%d/%m/%Y', clock: '%T', clock12: '%r' }));
    // The "C" locale is a computer with no language set: English words on a 24-hour clock.
    const users = once(() => (/^en_US\b/.test(native.locale.name) ? american()
        : /^(C|POSIX)\b/.test(native.locale.name) ? { ...american(), twelve: false } : languageOf(native.locale)));
    // Only English and the user's own language have their words here, so any other asked for gets the user's.
    const languageFor = (asked) => {
        const name = String(Array.isArray(asked) ? asked[0] ?? '' : asked ?? '').toLowerCase();
        if (!/^en\b/.test(name)) return users();
        return name === 'en' || name === 'en-us' ? american() : british();
    };

    // In seconds; `zone` as the standard's timeZone, a name or "+05:30", undefined for the computer's own.
    const offsetAt = (zone, date) => {
        if (zone !== undefined) {
            if (/^(etc\/)?(utc|gmt)$/i.test(zone)) return 0;
            const [, sign, hours, minutes] = /^([-+])([01]\d|2[0-3])(?::?([0-5]\d))?$/.exec(zone) ?? [];
            if (sign) return Number(sign + 1) * (hours * 3600 + (minutes ?? 0) * 60);
            const offset = native.zoneOffset(String(zone), date.getTime() / 1000);
            if (offset === undefined) throw new RangeError(`there is no time zone ${zone}`);
            if (offset !== null) return offset;
            lacks(A.date, 'timeZone');
        }
        return -date.getTimezoneOffset() * 60;
    };

    const two = (number) => String(number).padStart(2, '0');
    const numeral = (style, number) => (style === '2-digit' ? two(number % 100) : String(number));
    const named = (style, long, short) => (style === 'long' ? long : style === 'narrow' ? [...short][0] ?? '' : short).trim();
    const DAY = { year: 'numeric', month: 'numeric', day: 'numeric' };
    const CLOCK = { hour: 'numeric', minute: '2-digit', second: '2-digit' };
    const STYLES = {
        dateStyle: {
            full: { weekday: 'long', year: 'numeric', month: 'long', day: 'numeric' }, long: { year: 'numeric', month: 'long', day: 'numeric' },
            medium: { year: 'numeric', month: 'short', day: 'numeric' }, short: { year: '2-digit', month: 'numeric', day: 'numeric' },
        },
        timeStyle: { full: CLOCK, long: CLOCK, medium: CLOCK, short: { hour: 'numeric', minute: '2-digit' } },
    };
    const DATE_KEYS = ['weekday', 'year', 'month', 'day'], TIME_KEYS = ['hour', 'minute', 'second', 'fractionalSecondDigits'];
    // What is shown: the styles' parts, else those named, with `defaults` when none of `needed` is.
    const partsShown = (options, needed, defaults) => {
        if (options.dateStyle || options.timeStyle) {
            return { ...STYLES.dateStyle[options.dateStyle], ...STYLES.timeStyle[options.timeStyle] };
        }
        const out = Object.fromEntries([...DATE_KEYS, ...TIME_KEYS].filter((key) => options[key]).map((key) => [key, options[key]]));
        return needed.some((key) => out[key]) ? out : { ...out, ...defaults };
    };

    const dayText = (names, want, at) => {
        const style = { Y: want.year, M: want.month, D: want.day };
        const shown = Object.keys(style).filter((key) => style[key]);
        const month = at.getUTCMonth();
        const inWords = ['long', 'short', 'narrow'].includes(want.month);
        // Written as `pattern` has them, without the parts not asked for; a part alone keeps only letters of its own.
        const join = (pattern, textOf) => pattern.map(({ key, own: unit, join: next, padded }, i) => {
            const kept = shown.length > 1 || LETTERS.test(unit) ? unit : '';
            return textOf(key, padded) + kept + (i + 1 < pattern.length ? next : '');
        }).join('');
        const asks = ({ key }) => style[key === 'N' ? 'M' : key];
        const year = numeral(want.year, at.getUTCFullYear());

        let date = '';
        if (inWords) {
            const short = want.month !== 'long';
            const inDate = want.day && want.month !== 'narrow';
            const words = short ? (inDate ? names.shortMonths : names.shortMonthsAlone) : inDate ? names.months : names.monthsAlone;
            // A month alone is its own word, where others number it ("12月").
            const pattern = (short ? names.wordedShort : names.worded).filter(asks);
            date = shown.length === 1 ? named(want.month, words[month], words[month])
                : join(pattern, (key) => (key === 'Y' ? year : key === 'D' ? numeral(want.day, at.getUTCDate())
                    : key === 'N' ? String(month + 1) : named(want.month, words[month], words[month])));
        } else if (shown.length > 0) {
            const whole = shown.length === 3;
            const several = shown.length > 1;
            const text = join(names.numbers.filter(asks), (key, padded) => (key === 'Y' ? year
                : numeral(padded && several ? '2-digit' : style[key], key === 'D' ? at.getUTCDate() : month + 1)));
            // The format whole: with what it begins and ends in.
            date = whole ? (names.before + text + names.numbers[2].join).trim() : text;
        }
        if (!want.weekday) return date;
        const day = at.getUTCDay(), weekday = named(want.weekday, names.days[day], names.shortDays[day]);
        if (date === '') return weekday;
        const place = names.worded.findIndex(({ key }) => key === 'W');
        return place === 0 ? weekday + names.worded[0].join + date : date + names.worded[place - 1].join + weekday;
    };

    const clockText = (names, want, options, at) => {
        const cycle = options.hour12 ?? (options.hourCycle ? /^h1[12]$/.test(options.hourCycle) : names.twelve);
        const twelve = Boolean(cycle), hours = at.getUTCHours();
        const nought = twelve ? (options.hourCycle === 'h11' && options.hour12 === undefined ? 0 : 12) : options.hourCycle === 'h24' ? 24 : 0;
        const hour = (twelve ? hours % 12 : hours) || nought;
        const fraction = want.fractionalSecondDigits ? `.${String(at.getUTCMilliseconds()).padStart(3, '0').slice(0, want.fractionalSecondDigits)}` : '';
        const clock = [want.hour && (twelve && want.hour !== '2-digit' ? String(hour) : two(hour)),
            want.minute && two(at.getUTCMinutes()), want.second && two(at.getUTCSeconds())].filter(Boolean).join(names.colon) + fraction;
        if (!want.hour || !twelve) return clock;
        const half = names.halves[hours < 12 ? 0 : 1];
        return names.halfFirst === null ? `${clock} ${half}` : half + names.halfFirst + clock;
    };

    for (const [name, needed, defaults] of [
        ['toLocaleDateString', DATE_KEYS, DAY], ['toLocaleTimeString', TIME_KEYS, CLOCK],
        ['toLocaleString', [...DATE_KEYS, ...TIME_KEYS], { ...DAY, ...CLOCK }],
    ]) {
        Object.defineProperty(Date.prototype, name, {
            configurable: true, writable: true,
            value(asked, options) {
                if (Number.isNaN(this.getTime())) return 'Invalid Date';
                const given = options ?? {};
                for (const key of ['era', 'dayPeriod', 'timeZoneName']) if (given[key]) lacks(A.date, key);
                const names = languageFor(asked), want = partsShown(given, needed, defaults);
                // Read as UTC from here on, whatever the zone.
                const at = new Date(this.getTime() + offsetAt(given.timeZone, this) * 1000);
                return [dayText(names, want, at), TIME_KEYS.some((key) => want[key]) ? clockText(names, want, given, at) : '']
                    .filter(Boolean).join(names.join);
            },
        });
    }

    // ---- globals ------------------------------------------------------------------------------------------

    const globals = {
        Vec2, Vec3, Vec4, Mat3, Mat4, engine, input, localStorage, createScriptProperties,
        shared: {},
        console: watched(A.console, { log: say, error: say, warn: say, info: say }),
    };
    const constants = {
        IScene: { BEFORE: 'before', AFTER: 'after' },
        IImageLayer: {
            ALIGN_CENTER: 'center', ALIGN_TOP: 'top', ALIGN_TOP_RIGHT: 'topright', ALIGN_RIGHT: 'right', ALIGN_BOTTOM_RIGHT: 'bottomright',
            ALIGN_BOTTOM: 'bottom', ALIGN_BOTTOM_LEFT: 'bottomleft', ALIGN_LEFT: 'left', ALIGN_TOP_LEFT: 'topleft',
        },
        ISoundLayer: { PLAYBACK_LOOP: 'loop', PLAYBACK_RANDOM: 'random', PLAYBACK_SINGLE: 'single' },
        IAnimationLayer: { REQUEST_POLICY_QUEUE: 'queue', REQUEST_POLICY_FORCE: 'force' },
        IEngineAnimationOptions: { EASING_LINEAR: 'linear', EASING_EASE_IN: 'easein', EASING_EASE_OUT: 'easeout', EASING_EASE_IN_OUT: 'easeinout' },
        IModelData: { POSITION: 'position', NORMAL: 'normal', TANGENT_SIGNED: 'tangentsigned', UV: 'uv', UV_VEC4: 'uvvec4', COLOR: 'color' },
        // The reference gives the states no numbers; items compare with these.
        MediaPlaybackEvent: { PLAYBACK_STOPPED: 0, PLAYBACK_PLAYING: 1, PLAYBACK_PAUSED: 2 },
        MediaPropertiesEvent: { CONTENT_TYPE_MUSIC: 'music', CONTENT_TYPE_VIDEO: 'video', CONTENT_TYPE_IMAGE: 'image', CONTENT_TYPE_UNKNOWN: '' },
    };
    for (const [name, values] of Object.entries(constants)) globals[name] = watched(A.constant, values);
    // Its callbacks would run as whichever script is running when the engine collects.
    delete globalThis.FinalizationRegistry;

    for (const [name, value] of Object.entries(globals)) Object.defineProperty(globalThis, name, { value, writable: true, configurable: true });
    for (const [name, get] of [
        ['thisLayer', () => (loading || !current ? null : current.layer)],
        ['thisObject', () => (loading || !current ? null : current.object)],
        ['thisScene', () => { insideOnly('thisScene'); return thisScene; }],
    ]) Object.defineProperty(globalThis, name, { get, configurable: true });

    // ---- running the scripts ------------------------------------------------------------------------------

    // `kind` is NOTE.broken for one its own errors end, NOTE.stopped for one past a limit.
    function stop(index, why, kind = NOTE.stopped) {
        const script = scripts.find((other) => other.index === index);
        if (!script || script.stopped) return;
        script.stopped = true;
        script.exports = {};
        for (const running of [timers, tweens]) {
            for (const one of running) if (one.script === script) running.delete(one);
        }
        for (const run of runs) run.heard = run.heard.filter((one) => one.script !== script);
        // Where the scene has nothing to say, what it gave stands.
        for (const field of fields) if (field.follows && field.writer === script) field.follow(field.base);
        for (const one of [...runs, ...systems, ...sounds]) if (one.writer === script) one.restore();
        native.note(kind, index, why);
    }

    // What `work` gives; undefined when it failed, which is told, and may stop the script.
    const guarded = (script, work) => {
        current = script;
        const out = work();
        current = null;
        if (native.failed === null) {
            script.throws = 0;
            return out;
        }
        const why = native.failed;
        native.failed = null;
        if (native.ranAway) {
            stop(script.index, why);
        } else if (loading) {
            // Nothing of it can run, whatever the count of throws.
            stop(script.index, `it did not load: ${why}`, NOTE.broken);
        } else if (++script.throws >= MAX_THROWS) {
            stop(script.index, why, NOTE.broken);
        } else if (script.told !== why) {
            // Of one that throws something new without end the daemon passes over most.
            script.told = why;
            native.note(NOTE.failed, script.index, why);
        }
        return undefined;
    };
    const call = (script, fn, value) => (typeof fn === 'function' ? guarded(script, () => native.call(script.index, fn, value)) : undefined);
    const CURSOR_EVENTS = ['cursorEnter', 'cursorLeave', 'cursorMove', 'cursorDown', 'cursorUp', 'cursorClick'];
    // Every function of a script's that is called: load() tells of any other.
    const HANDLERS = ['init', 'update', 'applyUserProperties', 'applyGeneralSettings', 'resizeScreen', 'mediaStatusChanged', 'mediaPlaybackChanged',
        'mediaPropertiesChanged', 'mediaThumbnailChanged', 'mediaTimelineChanged', ...CURSOR_EVENTS];
    const handlerOf = (script, event) => {
        const fn = HANDLERS.includes(event) ? script.exports[event] : undefined;
        return typeof fn === 'function' ? fn : undefined;
    };
    // Every script that has the event, in the scene's order, each given a value of its own.
    const tell = (event, value) => {
        for (const script of scripts) {
            const fn = handlerOf(script, event);
            if (fn) call(script, fn, value());
        }
    };
    // A function whose parameter and result are the value the script is bound to. What it gives is taken within its call:
    // turning that into the field's kind may run the script's own code.
    const drive = (script, event) => {
        const fn = handlerOf(script, event);
        if (fn) call(script, (value) => script.field.write(fn(value), true), script.field.read());
    };

    const build = (scene) => {
        started = seconds;
        canvas = new Vec2(...scene.canvas);
        scene.runs.forEach((run, id) => { runs.push(new Run(id, run)); });
        scene.systems.forEach((system, id) => { systems.push(new ParticleSystem(id, system)); });
        scene.sounds.forEach((sound, id) => { sounds.push(new Sound(id, sound)); });
        for (const info of scene.layers) {
            info.initial = [];
            layers.push(new (KINDS[info.kind] ?? Layer)(info));
        }
        // By the field's owner, ScriptTarget::Owner.
        const owners = [
            () => thisScene,
            ({ layer }) => layers[layer],
            ({ layer, item }) => layers[layer].effects[item],
            ({ layer, item, pass }) => layers[layer].effects[item].materials[pass],
            ({ layer, item }) => layers[layer].animationLayers[item],
            ({ layer }) => layers[layer].instance,
        ];
        scene.fields.forEach((from, id) => {
            const field = new Field(id, from.name, from.type, from.value, from.follows === true, from.unset === true);
            field.run = runs[from.run] ?? null;
            field.animation = from.animation ?? null;
            fields.push(field);
            const object = owners[from.owner](from);
            object[HOLD](field);
            if (from.owner === 1) {
                // As scene.json has it: one that something drives is an object with its value in it.
                const driven = from.script !== undefined || from.follows === true;
                const plain = Array.isArray(field.value) ? field.value.join(' ') : field.value;
                layers[from.layer].info.initial.push([field.name, driven ? { value: plain } : plain]);
            }
            if (from.script !== undefined) {
                scripts.push({
                    index: id, field, object, layer: layers[from.layer] ?? null, source: from.script, given: from.properties ?? {},
                    exports: {}, throws: 0, told: null, stopped: false, readsPointer: false,
                });
            }
        });
        for (const id of scene.given) {
            fields[id].given = true;
            list(fields[id]);
        }
    };

    // What the layers show now: the length of each sheet's or video's run, the sheet by its place in `sheets`.
    const showPictures = ({ sheets, runs: told, sheetsLeftOut, videosLeftOut }) => {
        const alike = new Map();
        for (const run of runs) run.alike = [];
        for (const [id, length, sheet, same] of told) {
            runs[id].refit(length, sheet === null || length === 0 ? null : sheets[sheet]);
            if (same !== null && same !== undefined) alike.set(same, [...(alike.get(same) ?? []), runs[id]]);
        }
        for (const all of alike.values()) {
            const last = all.reduce((one, other) => (other.word > one.word ? other : one));
            for (const run of all) {
                run.alike = all.filter((other) => other !== run);
                if (run !== last) run.like(last);
            }
        }
        layers.forEach(({ info }, place) => {
            info.sheetLeftOut = sheetsLeftOut.includes(place);
            info.videoLeftOut = videosLeftOut.includes(place);
        });
    };

    // What plays on the computer, as far as it changed; its state before the rest, as some scripts take the rest only while
    // it plays.
    const tellMedia = ({ state, properties, thumbnail, timeline }) => {
        if (state !== undefined) tell('mediaPlaybackChanged', () => watched(A.event, { state }));
        if (properties) tell('mediaPropertiesChanged', () => watched(A.event, properties));
        if (thumbnail) {
            const { colors } = thumbnail;
            tell('mediaThumbnailChanged', () => watched(A.event, {
                hasThumbnail: thumbnail.hasThumbnail, primaryColor: new Vec3(...colors[0]), secondaryColor: new Vec3(...colors[1]),
                tertiaryColor: new Vec3(...colors[2]), textColor: new Vec3(...colors[3]), highContrastColor: new Vec3(...colors[4]),
            }));
        }
        if (timeline) tell('mediaTimelineChanged', () => watched(A.event, timeline));
    };

    // ---- the pointer: the reference's cursor events ------------------------------------------------------

    // The layers whose scripts have a cursor event, in the scene's order; those the pointer is over; and those the left
    // button went down on, which hear of it alone until it is released, null while it is not down.
    let cursorLayers = [];
    let hovered = [];
    let pressed = null;
    // And which bone of each, by CursorEvent's hitBox, until the next press.
    let pressedOn = new Map();
    // The pointer is over the screen, as the layers last heard; and where it was then, in the scene.
    let present = false;
    let heardAt = null;

    // How far the screen moves a layer that keeps to a side of it, or is in one that does: `sides` has each side's by its name.
    const keptToSide = (layer) => {
        for (let at = layer; at !== null; at = at.getParent()) {
            if (at instanceof TextLayer && Object.hasOwn(cursor.sides, at.anchor)) return cursor.sides[at.anchor];
        }
        return [0, 0];
    };
    // `world` on the layer, from its top left corner in its own units, y down, and whether that is within it: an image or
    // text layer reacts anywhere within its bounds, transparent parts too, and hidden ones -- items hide the layers they
    // catch the pointer with. Where it is drawn: the camera parallax moves
    // a layer without a parent by the pointer's `shift` times its depth, and those within it with it.
    const drawnAt = (layer, world) => {
        let root = layer;
        for (let parent = root.getParent(); parent !== null; parent = parent.getParent()) root = parent;
        const depth = root.parallaxDepth;
        const shift = cursor.shift;
        const [across, up] = keptToSide(layer);
        return new Vec3(world.x - shift.x * depth.x - across, world.y - shift.y * depth.y - up, 0);
    };
    const placeOn = (layer, world) => {
        const { size: [w, h] = [0, 0], corner: [x0, y0] = [0, 0] } = layer.info;
        const local = layer[WORLD]().inverse().transformPoint(drawnAt(layer, world));
        const at = new Vec3(local.x - x0, y0 + h - local.y, 0);
        return { at, inside: at.x >= 0 && at.x <= w && at.y >= 0 && at.y <= h };
    };
    // Nor where a composition layer it is attached to cuts it off.
    const seenAt = (layer, world) => {
        for (let at = layer; at !== undefined; at = layers[at.info.cutBy]) if (!placeOn(at, world).inside) return false;
        return true;
    };
    const under = (world) => cursorLayers.filter((layer) => layer.solid !== false && layer.info.size && seenAt(layer, world));
    // What `input` gives. `state`: null for away, else { screen, world, down, shift, sides }, the positions as [x, y].
    const aim = (state) => {
        cursorDown = state !== null && state.down;
        if (state !== null) cursor = { screen: new Vec2(...state.screen), world: new Vec2(...state.world), shift: new Vec2(...state.shift), sides: state.sides };
    };
    // The state the last turn's update() was shown, which the layers hear of at the start of the next; undefined for none.
    // INFERRED: what a layer hears is matched where the frame that state was shown in drew it, after update() and what gives
    // way to an animation that plays, as items have a small layer follow the pointer to hear of its every move. The handlers
    // still run before timers, tweens and update(), which so have the last word on the frame.
    let toHear;
    // The cursor events of the state the pointer went to next, as [layer, event, world, place on the layer, bone], in order: worked out
    // against the layers as they stand, told later (tellPointer()).
    const eventsOf = (state) => {
        const heard = [];
        const to = (layer, event, world) => heard.push([layer, event, world, placeOn(layer, world).at, pressed !== null || event === 'cursorUp' || event === 'cursorClick' ? pressedOn.get(layer) : undefined]);
        const hover = (over, world) => {
            for (const layer of hovered) if (!over.includes(layer)) to(layer, 'cursorLeave', world);
            for (const layer of over) if (!hovered.includes(layer)) to(layer, 'cursorEnter', world);
            hovered = over;
        };
        const was = heardAt;
        const arrived = !present;
        present = state !== null;
        if (state === null) {
            if (pressed !== null) for (const layer of pressed) to(layer, 'cursorUp', was);
            if (was) hover([], was);
            pressed = null;
            return heard;
        }
        const world = heardAt = new Vec2(...state.world);
        const moved = !was || !world.equals(was);
        const over = under(world);
        if (pressed !== null && pressed.length > 0) {
            if (moved) for (const layer of pressed) to(layer, 'cursorMove', world);
        } else {
            hover(over, world);
            if (moved) for (const layer of over) to(layer, 'cursorMove', world);
        }
        if (state.down && pressed === null) {
            // Arriving with the button down, it went down elsewhere, or before the scene was told: on no layer.
            pressed = arrived ? [] : over;
            pressedOn = new Map(pressed.map((layer) => [layer, layer.skeleton?.at(drawnAt(layer, world))]));
            for (const layer of pressed) to(layer, 'cursorDown', world);
        } else if (!state.down && pressed !== null) {
            const downOn = pressed;
            pressed = null;
            for (const layer of new Set([...over, ...downOn])) to(layer, 'cursorUp', world);
            for (const layer of downOn) if (over.includes(layer)) to(layer, 'cursorClick', world);
            hover(over, world);
        }
        return heard;
    };
    // `input` showing the state heard of meanwhile.
    const tellPointer = (state, heard) => {
        aim(state);
        for (const [layer, event, world, at, hitBox] of heard) {
            for (const script of scripts) {
                const fn = script.layer === layer ? handlerOf(script, event) : undefined;
                if (fn) call(script, fn, watched(A.event, { worldPosition: new Vec3(world.x, world.y, 0), localPosition: at.copy(), hitBox }));
            }
        }
    };

    const load = () => {
        for (const script of scripts) {
            loading = true;
            const exports = guarded(script, () => native.load(script.index, script.source));
            loading = false;
            delete script.source;
            if (exports === undefined) continue;
            script.exports = exports;
            // Among them animationEvent: how scene.json has an animation's events is not known.
            for (const name of Object.keys(exports)) {
                if (typeof exports[name] === 'function' && !HANDLERS.includes(name)) native.lacks(A.handler, `${name}()`, script.index);
            }
            // It would give other values on a screen of another size, though it only waits to be told of one.
            if (typeof script.exports.resizeScreen === 'function') answer.screenRead = true;
        }
        cursorLayers = layers.filter((layer) => scripts.some((script) => script.layer === layer &&
            CURSOR_EVENTS.some((event) => typeof script.exports[event] === 'function')));
    };

    // One frame, `message` being what happened since the last one. Answers when the scripts next have something to
    // do: now for at every frame, a later time, or -1 for not before something happens.
    function turn(now, message) {
        const first = message?.scene !== undefined;
        frametime = first ? 0 : Math.max(now - seconds, 0);
        seconds = now;
        if (message?.screen) screen = new Vec2(...message.screen);
        if (message?.settings) Object.assign(settings, message.settings);
        if (message?.storage) tellStorage(message.storage);
        for (const buffers of audio) hear(buffers);
        if (first) build(message.scene);
        for (const [place, bones] of message?.bones ?? []) layers[place].skeleton.stand(bones);
        for (const [place, point] of message?.pins ?? []) layers[place].info.pin = placed(point);
        for (const [place, corner, size] of message?.boxes ?? []) Object.assign(layers[place].info, { corner, size });
        // With the boxes the last frame drew and its bones, those scripts set among them, before anything moves the layers from where it did.
        const heard = toHear === undefined ? null : [toHear, eventsOf(toHear)];
        toHear = undefined;
        for (const skeleton of skeletons) skeleton.begin();
        // Before anything a script does moves it or adds to those who hear of it.
        const ended = runs.filter((run) => run.video && run.came()).flatMap(({ heard }) => [...heard]);
        if (message?.pictures) showPictures(message.pictures);
        for (const [id, value] of message?.values ?? []) fields[id].follow(value);
        // Of what was last answered, so not of one that has more to say.
        for (const id of message?.finished ?? []) if (!systems[id].dirty) systems[id].finished = true;
        for (const [id, starts, stands] of message?.sounding ?? []) if (sounds[id].starts === starts) sounds[id].stands = stands;
        if (first) {
            load();
            for (const script of scripts) drive(script, 'init');
            tell('applyUserProperties', userProperties);
            tell('applyGeneralSettings', () => watched(A.event, { language: message.language }));
        } else {
            if (message?.screen) tell('resizeScreen', () => new Vec2(screen.x, screen.y));
            if (message?.settings) {
                const changed = Object.entries(message.settings);
                tell('applyUserProperties', () => Object.fromEntries(changed.map(([name, value]) => [name, shown(value)])));
            }
        }
        if (message?.media) {
            const { enabled } = message.media;
            if (enabled !== undefined) tell('mediaStatusChanged', () => watched(A.event, { enabled }));
            tellMedia(message.media);
        }
        // Once a frame, however short it is.
        for (const { script, callback } of ended) if (!script.stopped) call(script, callback);
        if (heard) tellPointer(...heard);
        if (message?.pointer !== undefined) aim(toHear = message.pointer);
        // Either may end another of its kind, which then runs no more.
        for (const timer of [...timers].filter((other) => other.due <= seconds).sort((a, b) => a.due - b.due)) {
            if (!timers.has(timer)) continue;
            if (timer.every) timer.due = Math.max(timer.due + timer.every, seconds);
            else timers.delete(timer);
            call(timer.script, timer.callback);
        }
        for (const tween of [...tweens]) if (tweens.has(tween)) call(tween.script, tween.step);
        for (const script of scripts) drive(script, 'update');
        for (const field of fields) if (field.run !== null) field.giveWay();
        answerStorage();

        // What the answer has no room for waits for the next one, first in line.
        let sent = 0;
        while (sent < dirty.length && dirty[sent].answer()) ++sent;
        dirty = dirty.slice(sent);
        const holds = skeletons.filter((skeleton) => skeleton.answer()).length > 0;
        if (toHear !== undefined || holds || dirty.length > 0 || scripts.some((script) => typeof script.exports.update === 'function')) return seconds;
        let next = Infinity;
        for (const timer of timers) next = Math.min(next, timer.due);
        for (const tween of tweens) next = Math.min(next, Math.max(tween.begin, seconds));
        for (const run of runs) if (run.heard.length > 0) next = Math.min(next, Math.max(run.nextEnd(), seconds));
        return next === Infinity ? -1 : next;
    }

    return answer;
})
