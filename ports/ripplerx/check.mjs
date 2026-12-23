// RipplerX in node: the DSP module in a minimal CLAP host, linked to the editor module as the plugin window links them.
// Checks that the voice count is part of the state, survives a reopened window and reaches a second instance (openDAW
// issue 655), and that a state of an older build still loads.
// Usage: node check.mjs <ripplerx.wclap folder> [<module.wasm of an older build>]

import assert from "node:assert/strict"
import {readFileSync} from "node:fs"
import {join} from "node:path"
import vm from "node:vm"

const SAMPLE_RATE = 48000
const BLOCK = 128
const FRAME = {POLYPHONY: 64, PROGRAM: 66}
const DEFAULT_VOICES = 8
const VALTYPE = {i32: 0x7f, i64: 0x7e, f32: 0x7d, f64: 0x7c}

const trampoline = (params, results, fn) => {
    const name = text => [text.length, ...[...text].map(letter => letter.charCodeAt(0))]
    const section = (id, bytes) => [id, bytes.length, ...bytes]
    const type = [1, 0x60, params.length, ...params.map(kind => VALTYPE[kind]), results.length, ...results.map(kind => VALTYPE[kind])]
    const bytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        ...section(1, type), ...section(2, [1, ...name("e"), ...name("f"), 0x00, 0x00]), ...section(7, [1, ...name("f"), 0x00, 0x00])])
    return new WebAssembly.Instance(new WebAssembly.Module(bytes), {e: {f: fn}}).exports.f
}

class Host {
    static async load(path) {
        const holder = {memory: null}
        const view = () => new DataView(holder.memory.buffer)
        const BADF = 8
        const wasi = {
            clock_time_get: (_id, _precision, pointer) => (view().setBigUint64(pointer, BigInt(Math.round(performance.now() * 1e6)), true), 0),
            environ_sizes_get: (count, size) => (view().setUint32(count, 0, true), view().setUint32(size, 0, true), 0),
            environ_get: () => 0,
            fd_write: (_fd, vectors, count, written) => {
                let total = 0
                for (let index = 0; index < count; index++) {total += view().getUint32(vectors + index * 8 + 4, true)}
                view().setUint32(written, total, true)
                return 0
            },
            fd_read: () => BADF, fd_seek: () => BADF, fd_sync: () => 0, fd_close: () => 0,
            proc_exit: code => {throw new Error(`proc_exit ${code}`)}
        }
        const {instance} = await WebAssembly.instantiate(readFileSync(path), {wasi_snapshot_preview1: wasi})
        holder.memory = instance.exports.memory
        instance.exports._initialize?.()
        return new Host(instance.exports)
    }

    constructor(exports) {
        this.memory = exports.memory
        this.table = exports.__indirect_function_table
        this.malloc = exports.malloc
        this.toPage = () => {}
        this.callback = false
        this.notes = []
        const entry = exports.clap_entry.value
        assert.ok(this.fn(entry + 12)(this.string("/")), "entry init")
        const factory = this.fn(entry + 20)(this.string("clap.plugin-factory"))
        const descriptor = this.fn(factory + 4)(factory, 0)
        this.version = this.cstr(this.u32(descriptor + 32))
        this.createHost()
        this.plugin = this.fn(factory + 8)(factory, this.host, this.u32(descriptor + 12))
        assert.ok(this.plugin, "create")
        assert.ok(this.fn(this.plugin + 8)(this.plugin), "init")
        const extension = name => this.fn(this.plugin + 40)(this.plugin, this.string(name))
        this.state = extension("clap.state")
        this.webview = extension("clap.webview/3")
        this.inputs = this.fn(extension("clap.audio-ports"))(this.plugin, 1)
        this.createProcess()
        assert.ok(this.fn(this.plugin + 16)(this.plugin, SAMPLE_RATE, 1, BLOCK), "activate")
        assert.ok(this.fn(this.plugin + 24)(this.plugin), "start_processing")
        this.run(1)
    }

    get view() {return new DataView(this.memory.buffer)}
    get bytes() {return new Uint8Array(this.memory.buffer)}
    u32(pointer) {return this.view.getUint32(pointer, true)}
    fn(pointer) {return this.table.get(this.u32(pointer))}
    cstr(pointer) {
        const bytes = this.bytes
        return new TextDecoder().decode(bytes.slice(pointer, bytes.indexOf(0, pointer)))
    }
    string(text) {
        const encoded = new TextEncoder().encode(`${text}\0`)
        const pointer = this.malloc(encoded.length)
        this.bytes.set(encoded, pointer)
        return pointer
    }
    install(pointer, params, results, fn) {
        const index = this.table.grow(1)
        this.table.set(index, trampoline(params, results, fn))
        this.view.setUint32(pointer, index, true)
    }

    createHost() {
        const host = this.malloc(48)
        this.view.setUint32(host, 1, true)
        this.view.setUint32(host + 4, 2, true)
        this.view.setUint32(host + 8, 0, true)
        this.view.setUint32(host + 12, 0, true)
        const strings = ["ripplerx check", "open-webclap", "", "1"].map(text => this.string(text))
        strings.forEach((pointer, index) => this.view.setUint32(host + 16 + index * 4, pointer, true))
        const webview = this.malloc(4)
        this.install(webview, ["i32", "i32", "i32"], ["i32"], (_host, pointer, size) => {
            this.toPage(this.bytes.slice(pointer, pointer + size))
            return 1
        })
        this.install(host + 32, ["i32", "i32"], ["i32"], (_host, id) => this.cstr(id) === "clap.webview/3" ? webview : 0)
        this.install(host + 36, ["i32"], [], () => {})
        this.install(host + 40, ["i32"], [], () => {})
        this.install(host + 44, ["i32"], [], () => {this.callback = true})
        this.host = host
    }

    createProcess() {
        this.process = this.malloc(40)
        this.event = this.malloc(40)
        this.inEvents = this.malloc(12)
        this.install(this.inEvents + 4, ["i32"], ["i32"], () => this.notes.length)
        this.install(this.inEvents + 8, ["i32", "i32"], ["i32"], (_list, index) => {
            const view = this.view
            this.bytes.fill(0, this.event, this.event + 40)
            view.setUint32(this.event, 40, true)
            view.setInt32(this.event + 16, -1, true)
            view.setInt16(this.event + 24, this.notes[index], true)
            view.setFloat64(this.event + 32, 1.0, true)
            return this.event
        })
        this.outEvents = this.malloc(8)
        this.install(this.outEvents + 4, ["i32", "i32"], ["i32"], () => 1)
        const stereo = () => {
            const buffer = this.malloc(24)
            const channels = this.malloc(8)
            const samples = [this.malloc(BLOCK * 4), this.malloc(BLOCK * 4)]
            this.bytes.fill(0, buffer, buffer + 24)
            samples.forEach((pointer, index) => {
                this.bytes.fill(0, pointer, pointer + BLOCK * 4)
                this.view.setUint32(channels + index * 4, pointer, true)
            })
            this.view.setUint32(buffer, channels, true)
            this.view.setUint32(buffer + 8, 2, true)
            return {buffer, samples}
        }
        this.input = stereo()
        this.output = stereo()
        this.ostream = this.malloc(8)
        this.install(this.ostream + 4, ["i32", "i32", "i64"], ["i64"], (_stream, pointer, size) => {
            this.written.push(...this.bytes.slice(pointer, pointer + Number(size)))
            return size
        })
        this.istream = this.malloc(8)
        this.install(this.istream + 4, ["i32", "i32", "i64"], ["i64"], (_stream, pointer, size) => {
            const count = Math.min(Number(size), this.source.length - this.cursor)
            this.bytes.set(this.source.subarray(this.cursor, this.cursor + count), pointer)
            this.cursor += count
            return BigInt(count)
        })
    }

    // the left output of these blocks, the notes start with the first one
    run(blocks, notes = []) {
        const result = new Float32Array(blocks * BLOCK)
        for (let block = 0; block < blocks; block++) {
            this.notes = block === 0 ? notes : []
            const view = this.view
            view.setBigInt64(this.process, -1n, true)
            view.setUint32(this.process + 8, BLOCK, true)
            view.setUint32(this.process + 12, 0, true)
            view.setUint32(this.process + 16, this.inputs > 0 ? this.input.buffer : 0, true)
            view.setUint32(this.process + 20, this.output.buffer, true)
            view.setUint32(this.process + 24, this.inputs, true)
            view.setUint32(this.process + 28, 1, true)
            view.setUint32(this.process + 32, this.inEvents, true)
            view.setUint32(this.process + 36, this.outEvents, true)
            assert.notEqual(this.fn(this.plugin + 36)(this.plugin, this.process), 0, "process")
            result.set(new Float32Array(this.memory.buffer, this.output.samples[0], BLOCK), block * BLOCK)
            if (this.callback) {
                this.callback = false
                this.fn(this.plugin + 44)(this.plugin)
            }
        }
        return result
    }

    save() {
        this.written = []
        assert.ok(this.fn(this.state)(this.plugin, this.ostream), "state save")
        return Uint8Array.from(this.written)
    }
    load(bytes) {
        this.source = bytes
        this.cursor = 0
        assert.ok(this.fn(this.state + 4)(this.plugin, this.istream), "state load")
        this.run(1)
    }
    receive(bytes) {
        const pointer = this.malloc(bytes.length)
        this.bytes.set(bytes, pointer)
        this.fn(this.webview + 8)(this.plugin, pointer, bytes.length)
    }
    setVoices(count) {
        this.receive(frame(FRAME.POLYPHONY, count))
        this.run(1)
    }
    chord() {return [48, 55, 64, 71].map(key => this.run(40, [key])).at(-1)}
}

const folder = process.argv[2]
const older = process.argv[3]

// The plugin window: the editor module, its frames relayed both ways as openDAW does
class Page {
    static #factory = null

    static async open(host) {
        if (Page.#factory === null) {
            globalThis.importScripts = () => {}
            globalThis.self = {location: {href: "http://localhost/"}}
            Page.#factory = vm.runInThisContext(`${readFileSync(join(folder, "ui/ui.js"), "utf8")};createWebclapUI`)
        }
        const page = new Page()
        const wasm = await WebAssembly.compile(readFileSync(join(folder, "ui/ui.wasm")))
        page.module = await Page.#factory({
            webclapHost: {send: bytes => page.outbox.push(bytes)},
            print: () => {}, printErr: () => {},
            instantiateWasm: (imports, done) => {
                WebAssembly.instantiate(wasm, imports).then(instance => done(instance, wasm))
                return {}
            }
        })
        page.host = host
        host.toPage = bytes => page.inbox.push(bytes)
        page.module._wclap_ui_set_screen(1920, 1080)
        assert.ok(page.module._wclap_ui_init(1), "page init")
        page.run(20)
        return page
    }

    constructor() {
        this.inbox = []
        this.outbox = []
        this.sent = []
        this.time = 0
    }

    run(frames) {
        for (let index = 0; index < frames; index++) {
            this.outbox.splice(0).forEach(bytes => {
                this.sent.push(bytes)
                this.host.receive(bytes)
            })
            this.host.run(6)
            this.inbox.splice(0).forEach(bytes => {
                const pointer = this.module._malloc(bytes.length)
                this.module.HEAPU8.set(bytes, pointer)
                this.module._wclap_ui_receive(pointer, bytes.length)
                this.module._free(pointer)
            })
            this.module._wclap_ui_frame(this.time += 16)
        }
    }

    // the voice menu in the top bar opens at the selected 8, two entries further down is 16
    async pickSixteenVoices() {
        const click = async (x, y) => {
            this.module._wclap_ui_mouse(0, x, y, 0, 0)
            this.module._wclap_ui_mouse(1, x, y, 1, 0)
            this.run(2)
            this.module._wclap_ui_mouse(2, x, y, 0, 0)
            // menus ignore clicks right after they open, by the real clock
            for (let wait = 0; wait < 5; wait++) {
                await new Promise(resolve => setTimeout(resolve, 100))
                this.run(5)
            }
        }
        await click(388, 22)
        await click(388, 117)
    }
    close() {this.host.toPage = () => {}}
    voicesSent() {return this.sent.filter(bytes => bytes[0] === FRAME.POLYPHONY).map(bytes => bytes[4])}
}

const frame = (type, value) => {
    const view = new DataView(new ArrayBuffer(8))
    view.setUint8(0, type)
    view.setInt32(4, value, true)
    return new Uint8Array(view.buffer)
}
const fresh = () => Host.load(join(folder, "module.wasm"))
const xml = state => Buffer.from(state).toString("latin1") // one character per byte
const voicesIn = state => Number(/ polyphony="(\d+)"/.exec(xml(state))?.[1])
const reference = async voices => {
    const host = await fresh()
    host.setVoices(voices)
    return host.chord()
}

const tests = []
const test = (name, body) => tests.push({name, body})

test("the state carries the voice count", async () => {
    const host = await fresh()
    assert.equal(voicesIn(host.save()), DEFAULT_VOICES)
    for (const count of [1, 4, 8, 12, 16]) {
        host.setVoices(count)
        assert.equal(voicesIn(host.save()), count)
    }
})

test("another instance plays the saved voice count (export, reload)", async () => {
    assert.notDeepEqual(await reference(1), await reference(16), "the count is audible")
    for (const count of [1, 4, 16]) {
        const host = await fresh()
        host.setVoices(count)
        const other = await fresh()
        other.load(host.save())
        assert.equal(voicesIn(other.save()), count)
        assert.deepEqual(other.chord(), await reference(count), `${count} voices sound the same`)
    }
})

test("more voices in a loaded state are ready to play", async () => {
    const saved = await fresh()
    saved.setVoices(16)
    const host = await fresh()
    host.setVoices(1)
    host.load(saved.save())
    assert.deepEqual(host.chord(), await reference(16))
})

test("a voice count out of range is limited", async () => {
    const host = await fresh()
    const state = host.save()
    state[xml(state).indexOf(' polyphony="') + ' polyphony="'.length] = "0".charCodeAt(0)
    host.load(state)
    assert.equal(voicesIn(host.save()), 1)
})

test("opening the window keeps the voice count and sends none", async () => {
    for (const count of [1, 8, 16]) {
        const host = await fresh()
        host.setVoices(count)
        const page = await Page.open(host)
        assert.deepEqual(page.voicesSent(), [])
        assert.equal(voicesIn(host.save()), count)
        page.close()
        const again = await Page.open(host)
        assert.deepEqual(again.voicesSent(), [])
        assert.equal(voicesIn(host.save()), count)
    }
})

test("the voice count picked in the window is saved and is there when it opens again", async () => {
    const host = await fresh()
    const page = await Page.open(host)
    await page.pickSixteenVoices()
    assert.deepEqual(page.voicesSent(), [16])
    assert.equal(voicesIn(host.save()), 16)
    page.close()
    const again = await Page.open(host)
    assert.equal(voicesIn(host.save()), 16)
    assert.deepEqual(again.voicesSent(), [])
})

test("a state loaded under an open window is not overwritten", async () => {
    const saved = await fresh()
    saved.setVoices(4)
    const host = await fresh()
    const page = await Page.open(host)
    host.load(saved.save())
    page.run(20)
    assert.deepEqual(page.voicesSent(), [])
    assert.equal(voicesIn(host.save()), 4)
})

test("picking a program keeps the voice count", async () => {
    const host = await fresh()
    host.setVoices(1)
    host.receive(frame(FRAME.PROGRAM, 14))
    host.run(2)
    assert.equal(voicesIn(host.save()), 1)
})

if (older !== undefined) {
    test("a state of the older build loads and sounds the same", async () => {
        const before = await Host.load(older)
        before.receive(frame(FRAME.PROGRAM, 14))
        before.run(2)
        const state = before.save()
        assert.ok(!xml(state).includes("polyphony"))
        const load = async host => {
            host.load(state)
            return host.chord()
        }
        const host = await fresh()
        assert.deepEqual(await load(host), await load(await Host.load(older)))
        assert.equal(voicesIn(host.save()), DEFAULT_VOICES)
    })
}

const failed = []
for (const {name, body} of tests) {
    try {
        await body()
        console.log(`ok   ${name}`)
    } catch (error) {
        failed.push(name)
        console.log(`FAIL ${name}\n     ${String(error.stack).split("\n").slice(0, 6).join("\n     ")}`)
    }
}
console.log(`${tests.length - failed.length} of ${tests.length} passed`)
process.exit(failed.length === 0 ? 0 : 1)
