// The ported plugins. Each gets a page at /<id>. The bundles are the ones openDAW hosts (assets.opendaw.studio),
// found by clap id in its index (HostedIndex), or the site's own (bundled); in dev, ?local loads the archive the
// build script left in build/.
// No DOM here: vite.config.ts reads this list too.

export type PluginKind = "instrument" | "audio-fx" | "midi-fx"

export type PluginEntry = {
    id: string
    name: string
    kind: PluginKind
    description: string
    clapId: string // the plugin, and how openDAW's index finds its hosted bundle
    archive: string // the local build of the bundle, relative to the repository root
    build: string // the script that builds it
    credit: string // the original plugin
    source: string // this port
    license: string
    bundled?: string // served by the site itself, for a plugin that is not in openDAW's catalogue
    panel?: boolean // a device panel of its own, shown above the window
    window?: boolean // false: the device panel is the plugin's only view (no clap.gui), no window is shown
}

// what a downloaded bundle is saved as
export const bundleFileName = (plugin: PluginEntry): string => `${plugin.id}.wclap.tar.gz`

const port = (name: string) => `https://github.com/andremichelle/open-webclap/tree/main/ports/${name}`

export const Plugins: ReadonlyArray<PluginEntry> = [
    {
        id: "obxf", name: "OB-Xf", kind: "instrument",
        description: "Virtual analog synth after the Oberheim OB-X, the continuation of OB-Xd",
        clapId: "org.surge-synth-team.OB-Xf",
        archive: "build/obxf/obxf.wclap.tar.gz", build: "scripts/build-obxf.sh",
        credit: "https://github.com/surge-synthesizer/OB-Xf", source: port("obxf"), license: "GPL-3.0-or-later"
    },
    {
        id: "six-sines", name: "Six Sines", kind: "instrument",
        description: "Small phase-modulation synth: six sine-based operators in a modulation matrix",
        clapId: "org.baconpaul.six-sines",
        archive: "build/six-sines/six-sines.wclap.tar.gz", build: "scripts/build-six-sines.sh",
        credit: "https://github.com/baconpaul/six-sines", source: port("six-sines"), license: "MIT (GPL-3.0 as built)"
    },
    {
        id: "ripplerx", name: "RipplerX", kind: "instrument",
        description: "Physically modeled percussion synth: mallet and noise exciters into coupled resonators",
        clapId: "com.tilr.ripplerx",
        archive: "build/ripplerx/ripplerx.wclap.tar.gz", build: "scripts/build-ripplerx.sh",
        credit: "https://github.com/tiagolr/ripplerx", source: port("ripplerx"), license: "GPL-3.0"
    },
    {
        id: "odin2", name: "Odin 2", kind: "instrument",
        description: "Polyphonic semi-modular synth: three oscillators, two filters, modulation matrix, effects",
        clapId: "com.thewavewarden.odin2",
        archive: "build/odin2/odin2.wclap.tar.gz", build: "scripts/build-odin2.sh",
        credit: "https://github.com/TheWaveWarden/odin2", source: port("odin2"), license: "GPL-3.0-or-later"
    },
    {
        id: "surge-xt", name: "Surge XT", kind: "instrument",
        description: "Hybrid synth: many oscillator, filter and effect types, deep modulation",
        clapId: "org.surge-synth-team.surge-xt",
        archive: "build/surge-xt/surge-xt.wclap.tar.gz", build: "scripts/build-surge-xt.sh",
        credit: "https://github.com/surge-synthesizer/surge", source: port("surge-xt"), license: "GPL-3.0-or-later"
    },
    {
        id: "helm", name: "Helm", kind: "instrument",
        description: "Polyphonic subtractive synth: unison oscillators, blendable filter, step sequencer, arpeggiator, effects",
        clapId: "org.tytel.helm",
        archive: "build/helm/helm.wclap.tar.gz", build: "scripts/build-helm.sh",
        credit: "https://github.com/mtytel/helm", source: port("helm"), license: "GPL-3.0-or-later"
    },
    {
        id: "coopiano", name: "coopiano", kind: "instrument",
        description: "Physically modelled piano: hammer, strings, soundboard, sympathetic resonance and room, no samples",
        clapId: "com.peterc.coopiano",
        archive: "build/coopiano/coopiano.wclap.tar.gz", build: "scripts/build-coopiano.sh",
        credit: "https://github.com/peterc/coopiano", source: port("coopiano"), license: "MIT"
    },
    {
        id: "oxo-synth2", name: "Oxo Synth2", kind: "instrument",
        description: "A recreation of Daichi Laboratory's Synth1: same 99 parameters, loads .sy1 patches, same sound",
        clapId: "com.oxo.music.oxosynth2",
        archive: "build/oxo-synth2/oxo-synth2.wclap.tar.gz", build: "scripts/build-oxo-synth2.sh",
        credit: "https://github.com/chab/oxo_synth2", source: port("oxo-synth2"), license: "MIT",
        bundled: "/bundled/oxo-synth2.wclap.tar.gz"
    },
    {
        id: "faust-aether", name: "Aether", kind: "instrument",
        description: "Hybrid synth in Faust: subtractive, 4-operator FM and additive engines, modulation matrix, 16-step sequencer, stereo effects",
        clapId: "org.faust.aether",
        archive: "build/faust-aether/faust-aether.wclap.tar.gz", build: "scripts/build-faust-aether.sh",
        credit: "https://github.com/sletz/faust-aether", source: port("faust-aether"), license: "MIT",
        bundled: "/bundled/faust-aether.wclap.tar.gz"
    },
    {
        id: "faust-elements", name: "Elements", kind: "instrument",
        description: "Mutable Instruments Elements in Faust: bow/blow/strike exciters, 52-mode resonator or strings, stereo reverb; web presets and sound atlas in the editor",
        clapId: "org.faust.elements",
        archive: "build/faust-elements/faust-elements.wclap.tar.gz", build: "scripts/build-faust-elements.sh",
        credit: "https://github.com/sletz/faust-elements", source: port("faust-elements"), license: "MIT",
        bundled: "/bundled/faust-elements.wclap.tar.gz"
    },
    {
        id: "droplets", name: "Droplets", kind: "instrument",
        description: "Stochastic water bubble synth after xoxos' Water: drips, splashes and rivers from a physical droplet model",
        clapId: "com.aquanodemusic.droplets",
        archive: "build/droplets/droplets.wclap.tar.gz", build: "scripts/build-droplets.sh",
        credit: "https://github.com/aquanodemusic/aquanode-plugins/tree/main/synths/droplets", source: port("droplets"),
        license: "AGPL-3.0"
    },
    {
        id: "radar", name: "Radar", kind: "instrument",
        description: "Loop player: a ray reflecting off segments drawn into a circle picks where in the sample to play",
        clapId: "com.andremichelle.radar",
        archive: "build/radar/radar.wclap.tar.gz", build: "scripts/build-radar.sh",
        credit: "https://github.com/andremichelle/radar", source: port("radar"), license: "MIT (AGPL-3.0 as built)",
        panel: true
    },
    {
        id: "dexed", name: "Dexed", kind: "instrument",
        description: "DX7 FM synthesizer: six operators, 32 algorithms, cartridge manager",
        clapId: "com.digital-suburban.dexed",
        archive: "build/dexed/dexed.wclap.tar.gz", build: "scripts/build-dexed.sh",
        credit: "https://github.com/asb2m10/dexed", source: port("dexed"), license: "GPL-3.0"
    },
    {
        id: "sc-dark", name: "Polarity SC Dark", kind: "audio-fx",
        description: "Spectral compressor with upward and downward compression",
        clapId: "de.polarity-music.polarity-sc-dark",
        archive: "build/sc-dark/polarity-sc-dark.wclap.tar.gz", build: "scripts/build-sc-dark.sh",
        credit: "https://github.com/polarity/plugin.nih.polarity-sc-dark", source: port("sc-dark"),
        license: "GPL-3.0-or-later"
    },
    {
        id: "open-spatial-delay", name: "OpenSpatialDelay", kind: "audio-fx",
        description: "Spatial delay: each echo placed in 3D space and moved along trajectories, binaural or stereo",
        clapId: "org.spatialmedialab.openspatialdelay",
        archive: "build/open-spatial-delay/open-spatial-delay.wclap.tar.gz",
        build: "scripts/build-open-spatial-delay.sh",
        credit: "https://github.com/Spatial-Media-Lab/OpenSpatialDelay", source: port("open-spatial-delay"),
        license: "GPL-3.0"
    },
    {
        id: "tapelectric", name: "TapElectric", kind: "audio-fx",
        description: "Tape deck atmosphere: power hum with six harmonics, EQ'd tape noise, drift, wobble and saturation",
        clapId: "com.aquanodemusic.tapelectric",
        archive: "build/tapelectric/tapelectric.wclap.tar.gz", build: "scripts/build-tapelectric.sh",
        credit: "https://github.com/aquanodemusic/aquanode-plugins/tree/main/effects/tapelectric",
        source: port("tapelectric"), license: "AGPL-3.0"
    },
    {
        id: "oxygen", name: "oXygen", kind: "audio-fx",
        description: "Mastering chain: graphic EQ, dynamic EQ, multiband compressor, stereo imager and maximizer",
        clapId: "com.wamphyre.oxygen",
        archive: "build/oxygen/oxygen.wclap.tar.gz", build: "scripts/build-oxygen.sh",
        credit: "https://github.com/Wamphyre/oXygen", source: port("oxygen"), license: "BSD-3-Clause (AGPL-3.0 as built)"
    },
    {
        id: "spectral-stretch", name: "Spectral Stretch", kind: "audio-fx",
        description: "Spectral time stretch, pitch shift and freeze: tracks the input as a bank of sine partials and " +
            "resynthesises them at another speed, pitch or grid, with a spectrograph of what it hears",
        clapId: "studio.opendaw.commons.spectral-stretch",
        archive: "build/spectral-stretch/spectral-stretch.wclap.tar.gz", build: "scripts/build-spectral-stretch.sh",
        credit: "https://github.com/kaiartikkas/SpectralStretch", source: port("spectral-stretch"),
        license: "AGPL-3.0", panel: true
    },
    {
        id: "wet-chorus", name: "WetChorus", kind: "audio-fx",
        description: "Bucket-brigade stereo chorus after a 1970s guitar combo, a demo of openDAW's device panel",
        clapId: "studio.opendaw.commons.wet-chorus",
        archive: "build/wet-chorus/wet-chorus.wclap.tar.gz", build: "scripts/build-wet-chorus.sh",
        credit: "https://github.com/yonie/WetChorus", source: port("wet-chorus"), license: "MIT",
        bundled: "/bundled/wet-chorus.wclap.tar.gz"
    },
    {
        id: "signalsmith-chorus", name: "Signalsmith Chorus", kind: "audio-fx",
        description: "Six-voice stereo chorus",
        clapId: "uk.co.signalsmith.basics.chorus",
        archive: "build/signalsmith-basics/signalsmith-basics.wclap.tar.gz", build: "scripts/build-signalsmith-basics.sh",
        credit: "https://github.com/Signalsmith-Audio/basics", source: port("signalsmith-basics"), license: "MIT",
        panel: true
    },
    {
        id: "signalsmith-crunch", name: "Signalsmith Crunch", kind: "audio-fx",
        description: "Oversampled distortion and saturation with tone and low cut",
        clapId: "uk.co.signalsmith.basics.crunch",
        archive: "build/signalsmith-basics/signalsmith-basics.wclap.tar.gz", build: "scripts/build-signalsmith-basics.sh",
        credit: "https://github.com/Signalsmith-Audio/basics", source: port("signalsmith-basics"), license: "MIT",
        panel: true
    },
    {
        id: "signalsmith-dynamics", name: "Signalsmith Dynamics", kind: "audio-fx",
        description: "Compressor, expander and gate with knee, lookahead and a sidechain",
        clapId: "uk.co.signalsmith.basics.dynamics",
        archive: "build/signalsmith-basics/signalsmith-basics.wclap.tar.gz", build: "scripts/build-signalsmith-basics.sh",
        credit: "https://github.com/Signalsmith-Audio/basics", source: port("signalsmith-basics"), license: "MIT",
        panel: true
    },
    {
        id: "signalsmith-freq-shifter", name: "Signalsmith Frequency Shifter", kind: "audio-fx",
        description: "Single-sideband frequency shifter, with reflection or duplication at 0 Hz",
        clapId: "uk.co.signalsmith.basics.freq-shifter",
        archive: "build/signalsmith-basics/signalsmith-basics.wclap.tar.gz", build: "scripts/build-signalsmith-basics.sh",
        credit: "https://github.com/Signalsmith-Audio/basics", source: port("signalsmith-basics"), license: "MIT",
        panel: true
    },
    {
        id: "signalsmith-limiter", name: "Signalsmith Limiter", kind: "audio-fx",
        description: "Lookahead limiter with hold, release and channel link",
        clapId: "uk.co.signalsmith.basics.limiter",
        archive: "build/signalsmith-basics/signalsmith-basics.wclap.tar.gz", build: "scripts/build-signalsmith-basics.sh",
        credit: "https://github.com/Signalsmith-Audio/basics", source: port("signalsmith-basics"), license: "MIT",
        panel: true
    },
    {
        id: "signalsmith-reverb", name: "Signalsmith Reverb", kind: "audio-fx",
        description: "Feedback delay network reverb with early reflections and damping",
        clapId: "uk.co.signalsmith.basics.reverb",
        archive: "build/signalsmith-basics/signalsmith-basics.wclap.tar.gz", build: "scripts/build-signalsmith-basics.sh",
        credit: "https://github.com/Signalsmith-Audio/basics", source: port("signalsmith-basics"), license: "MIT",
        panel: true
    },
    {
        id: "signalsmith-analyser", name: "Signalsmith Analyser", kind: "audio-fx",
        description: "Bark-scale spectrum analyser",
        clapId: "uk.co.signalsmith.basics.analyser",
        archive: "build/signalsmith-basics/signalsmith-basics.wclap.tar.gz", build: "scripts/build-signalsmith-basics.sh",
        credit: "https://github.com/Signalsmith-Audio/basics", source: port("signalsmith-basics"), license: "MIT",
        panel: true
    },
    {
        id: "note-lab", name: "Note Lab", kind: "midi-fx",
        description: "The reference note effect: passes, harmonizes, echoes or holds the notes it gets",
        clapId: "studio.opendaw.note-lab",
        archive: "build/note-lab/note-lab.wclap.tar.gz", build: "scripts/build-note-lab.sh",
        credit: port("note-lab"), source: port("note-lab"), license: "MIT",
        bundled: "/bundled/note-lab.wclap.tar.gz"
    },
    {
        id: "hive", name: "Hive", kind: "midi-fx",
        description: "Note sequencer on a hexagonal grid: cursors walk the tiles' arrows and play their notes",
        clapId: "studio.opendaw.hive",
        archive: "build/hive/hive.wclap.tar.gz", build: "scripts/build-hive.sh",
        credit: port("hive"), source: port("hive"), license: "CC0-1.0",
        bundled: "/bundled/hive.wclap.tar.gz"
    },
    {
        id: "pearls", name: "Pearls", kind: "audio-fx",
        description: "Granular texture effect after Beads by Emilie Gillet: grains, delay and reverb, four recording qualities",
        clapId: "studio.opendaw.pearls",
        archive: "build/pearls/pearls.wclap.tar.gz", build: "scripts/build-pearls.sh",
        credit: "https://github.com/pichenettes/eurorack/tree/master/beads", source: port("pearls"), license: "MIT",
        bundled: "/bundled/pearls.wclap.tar.gz", panel: true
    },
    {
        id: "openrb-bass", name: "OpenRB 303", kind: "instrument",
        description: "Bass line synth from OpenRB-338's ReBirth engine: the TB-303, played by notes or by its own 32 patterns",
        clapId: "studio.opendaw.openrb.bass",
        archive: "build/openrb/openrb-bass.wclap.tar.gz", build: "scripts/build-openrb.sh",
        credit: "https://github.com/pingw33n/openrb-338", source: port("openrb"), license: "GPL-3.0-only",
        bundled: "/bundled/openrb-bass.wclap.tar.gz", panel: true, window: false
    },
    {
        id: "openrb-distortion", name: "OpenRB Distortion", kind: "audio-fx",
        description: "OpenRB-338's distortion: a clipper and a family of waveshapers",
        clapId: "studio.opendaw.openrb.distortion",
        archive: "build/openrb/openrb-distortion.wclap.tar.gz", build: "scripts/build-openrb.sh",
        credit: "https://github.com/pingw33n/openrb-338", source: port("openrb"), license: "GPL-3.0-only",
        bundled: "/bundled/openrb-distortion.wclap.tar.gz", panel: true, window: false
    },
    {
        id: "openrb-pcf", name: "OpenRB PCF", kind: "audio-fx",
        description: "OpenRB-338's pattern controlled filter: 55 rhythmic envelope patterns on a low or band pass",
        clapId: "studio.opendaw.openrb.pcf",
        archive: "build/openrb/openrb-pcf.wclap.tar.gz", build: "scripts/build-openrb.sh",
        credit: "https://github.com/pingw33n/openrb-338", source: port("openrb"), license: "GPL-3.0-only",
        bundled: "/bundled/openrb-pcf.wclap.tar.gz", panel: true, window: false
    },
    {
        id: "openrb-compressor", name: "OpenRB Compressor", kind: "audio-fx",
        description: "OpenRB-338's compressor, linked stereo",
        clapId: "studio.opendaw.openrb.compressor",
        archive: "build/openrb/openrb-compressor.wclap.tar.gz", build: "scripts/build-openrb.sh",
        credit: "https://github.com/pingw33n/openrb-338", source: port("openrb"), license: "GPL-3.0-only",
        bundled: "/bundled/openrb-compressor.wclap.tar.gz", panel: true, window: false
    },
    {
        id: "openrb-delay", name: "OpenRB Delay", kind: "audio-fx",
        description: "OpenRB-338's tempo synced delay in 16ths or 8th triplets",
        clapId: "studio.opendaw.openrb.delay",
        archive: "build/openrb/openrb-delay.wclap.tar.gz", build: "scripts/build-openrb.sh",
        credit: "https://github.com/pingw33n/openrb-338", source: port("openrb"), license: "GPL-3.0-only",
        bundled: "/bundled/openrb-delay.wclap.tar.gz", panel: true, window: false
    },
    {
        id: "openrb-808", name: "OpenRB 808", kind: "instrument",
        description: "OpenRB-338's TR-808 with its factory kit or the samples you bring (ReBirth.dll or sample files), played by notes or by its own patterns",
        clapId: "studio.opendaw.openrb.tr808",
        archive: "build/openrb/openrb-808.wclap.tar.gz", build: "scripts/build-openrb.sh",
        credit: "https://github.com/pingw33n/openrb-338", source: port("openrb"), license: "GPL-3.0-only",
        bundled: "/bundled/openrb-808.wclap.tar.gz", panel: true, window: false
    },
    {
        id: "openrb-909", name: "OpenRB 909", kind: "instrument",
        description: "OpenRB-338's TR-909 with its factory kit or the samples you bring (ReBirth.dll or sample files), played by notes or by its own patterns",
        clapId: "studio.opendaw.openrb.tr909",
        archive: "build/openrb/openrb-909.wclap.tar.gz", build: "scripts/build-openrb.sh",
        credit: "https://github.com/pingw33n/openrb-338", source: port("openrb"), license: "GPL-3.0-only",
        bundled: "/bundled/openrb-909.wclap.tar.gz", panel: true, window: false
    },
    {
        id: "glitchfest", name: "Glitchfest", kind: "audio-fx",
        description: "Glitch effect: twelve rows of stutter, tape, pitch and more, blocks drawn into patterns on the transport",
        clapId: "studio.opendaw.commons.glitchfest",
        archive: "build/glitchfest/glitchfest.wclap.tar.gz", build: "scripts/build-glitchfest.sh",
        credit: "https://github.com/andremichelle/opendaw-commons/tree/main/wclaps/glitchfest",
        source: "https://github.com/andremichelle/opendaw-commons/tree/main/wclaps/glitchfest", license: "MIT"
    },
    {
        id: "zl-compressor", name: "ZL Compressor", kind: "audio-fx",
        description: "Dynamic range processor with a sidechain equalizer, transfer curve and level history",
        clapId: "com.zlaudio.zlcompressor",
        archive: "build/zl-compressor/zl-compressor.wclap.tar.gz", build: "scripts/build-zl-compressor.sh",
        credit: "https://github.com/ZL-Audio/ZLCompressor", source: port("zl-compressor"), license: "AGPL-3.0",
        panel: true
    },
    {
        id: "zl-limiter", name: "ZL Limiter", kind: "audio-fx",
        description: "Lookahead limiter with true peak, oversampling, level history and loudness readouts",
        clapId: "com.zlaudio.zllimiter",
        archive: "build/zl-limiter/zl-limiter.wclap.tar.gz", build: "scripts/build-zl-limiter.sh",
        credit: "https://github.com/ZL-Audio/ZLLimiter", source: port("zl-limiter"), license: "AGPL-3.0",
        panel: true, window: false
    },
    {
        id: "zl-spectrum-equalizer", name: "ZL Spectrum Equalizer", kind: "audio-fx",
        description: "Spectrum equalizer with dynamic bands, spectrum analyzer and loudness matching",
        clapId: "com.zlaudio.zlspectrumequalizer",
        archive: "build/zl-spectrum-equalizer/zl-spectrum-equalizer.wclap.tar.gz", build: "scripts/build-zl-spectrum-equalizer.sh",
        credit: "https://github.com/ZL-Audio/ZLSpectrumEqualizer", source: port("zl-spectrum-equalizer"), license: "AGPL-3.0",
        panel: true
    },
    {
        id: "zl-inflator", name: "ZL Inflator", kind: "audio-fx",
        description: "Saturation that inflates the signal's loudness, with a curve control and oversampling",
        clapId: "com.zlaudio.zlinflator",
        archive: "build/zl-inflator/zl-inflator.wclap.tar.gz", build: "scripts/build-zl-inflator.sh",
        credit: "https://github.com/ZL-Audio/ZLInflator", source: port("zl-inflator"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "zl-warm", name: "ZL Warm", kind: "audio-fx",
        description: "Distortion and saturation with in and out meters",
        clapId: "com.zlaudio.zlwarm",
        archive: "build/zl-warm/zl-warm.wclap.tar.gz", build: "scripts/build-zl-warm.sh",
        credit: "https://github.com/ZL-Audio/ZLWarm", source: port("zl-warm"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "zl-lmatch", name: "ZL Loudness Match", kind: "audio-fx",
        description: "Loudness matching: measures the gain that matches the output's loudness to a reference",
        clapId: "com.zlaudio.zllmatch",
        archive: "build/zl-lmatch/zl-lmatch.wclap.tar.gz", build: "scripts/build-zl-lmatch.sh",
        credit: "https://github.com/ZL-Audio/ZLLMatch", source: port("zl-lmatch"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-spectrum", name: "Prism Spectrum", kind: "audio-fx",
        description: "FFT spectrum analyzer: calibrated dBFS levels, log, mel or linear scale, heatmap and fill modes, peak and pitch readouts",
        clapId: "studio.opendaw.prism.spectrum",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-oscilloscope", name: "Prism Oscilloscope", kind: "audio-fx",
        description: "Waveform display that locks to the fundamental's pitch with sub-sample triggering",
        clapId: "studio.opendaw.prism.oscilloscope",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-vectorscope", name: "Prism Vectorscope", kind: "audio-fx",
        description: "Stereo phase scope: XY, polar and M/S views, optionally in three colored bands",
        clapId: "studio.opendaw.prism.vectorscope",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-spectrogram", name: "Prism Spectrogram", kind: "audio-fx",
        description: "Scrolling frequency over time display with stereo energy and frequency reassignment",
        clapId: "studio.opendaw.prism.spectrogram",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-vumeter", name: "Prism VU Meter", kind: "audio-fx",
        description: "300 ms VU meter with an adjustable 0 VU reference and correlation, needles or bars",
        clapId: "studio.opendaw.prism.vumeter",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-lufsmeter", name: "Prism Loudness Meter", kind: "audio-fx",
        description: "ITU-R BS.1770 momentary, short-term and integrated loudness with true peak",
        clapId: "studio.opendaw.prism.lufsmeter",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-waveform", name: "Prism Waveform", kind: "audio-fx",
        description: "Scrolling waveform, mono or stereo, optionally colored by band energy",
        clapId: "studio.opendaw.prism.waveform",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    },
    {
        id: "prism-waterfall", name: "Prism Waterfall", kind: "audio-fx",
        description: "Spectrum history as layered ridges over up to 30 seconds",
        clapId: "studio.opendaw.prism.waterfall",
        archive: "build/prism/prism.wclap.tar.gz", build: "scripts/build-prism.sh",
        credit: "https://github.com/Boof2015/prism", source: port("prism"), license: "GPL-3.0",
        panel: true, window: false
    }
]
