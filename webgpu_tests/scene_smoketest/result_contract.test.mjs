import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

import {
    assertCompleteSceneResults,
    canvasScreenshotIsDataBearing,
    compositorCaptureTimeout,
    errorKinds,
    findMissingAutoloadTargets,
    sceneRunPassed,
    warmReloadResult,
} from './run_scenes.mjs';

const scenes = ['benchmark_sprites', 'benchmark_pbr'];
const browsers = ['chrome', 'firefox'];
const testDirectory = dirname(fileURLToPath(import.meta.url));

function completeResults() {
    return browsers.flatMap(browser => scenes.map(scene => ({ browser, scene, status: 'PASS' })));
}

test('scene result contract accepts a complete all-pass matrix', () => {
    assert.doesNotThrow(() => assertCompleteSceneResults(completeResults(), scenes, browsers));
});

test('scene result contract rejects the former all-skipped false green', () => {
    const results = browsers.flatMap(browser => scenes.map(scene => ({
        browser,
        scene,
        status: 'SKIP',
        reason: 'not exported',
    })));

    assert.throws(
        () => assertCompleteSceneResults(results, scenes, browsers),
        /Incomplete scene smoketest:.*chrome\/benchmark_sprites: SKIP \(not exported\)/,
    );
});

test('scene result contract rejects a missing browser result', () => {
    const results = completeResults();
    results.pop();

    assert.throws(
        () => assertCompleteSceneResults(results, scenes, browsers),
        /expected 4 results, found 3; firefox\/benchmark_pbr: expected one result, found 0/,
    );
});

test('a scene cannot pass when the engine never starts', () => {
    assert.equal(sceneRunPassed({
        engineStarted: false,
        totalErrors: 0,
        maxErrors: 0,
        deviceLost: false,
        blankCanvas: false,
        unmatchedPatterns: [],
    }), false);
});

test('a scene needs a data-bearing compositor screenshot', () => {
    assert.equal(canvasScreenshotIsDataBearing(2499), false);
    assert.equal(canvasScreenshotIsDataBearing(2500), true);
});

test('a warm reload passes only when it used the shader cache', () => {
    const cold = { status: 'PASS', shaderRdMiss: 39, framesDrawn: 500, errorKinds: [] };
    const warm = { status: 'PASS', shaderRdMiss: 5, framesDrawn: 600, errorKinds: [] };

    assert.equal(warmReloadResult(cold, warm).status, 'PASS');
    // The same number of misses: the second load compiled everything again and proves nothing.
    assert.match(warmReloadResult(cold, { ...warm, shaderRdMiss: 39 }).reason, /did not use the shader cache/);
    assert.equal(warmReloadResult(cold, { ...warm, shaderRdMiss: 39 }).status, 'FAIL');
    // No counter at all (a build without the channel) cannot prove a hit either.
    assert.equal(warmReloadResult(cold, { ...warm, shaderRdMiss: null }).status, 'FAIL');
});

test('a warm reload that aborts after the banner fails the scene', () => {
    // RL-063 on a threaded template: the cold checks pass, the engine is dead, no frame is drawn.
    const cold = { status: 'PASS', shaderRdMiss: 39, framesDrawn: 500, errorKinds: [] };
    const result = warmReloadResult(cold, { status: 'PASS', shaderRdMiss: 0, framesDrawn: 0, errorKinds: ['Aborted(Assertion failed)'] });

    assert.equal(result.status, 'FAIL');
    assert.match(result.reason, /drew no frame \(ShaderRD misses: cold 39, warm 0\)/);
});

test('a warm reload cannot log an error the cold load did not', () => {
    // RL-063 without threads: a black frame, and one error per draw.
    const noise = errorKinds(["ERROR: The transform's origin and target can't be equal."]);
    const cold = { status: 'PASS', shaderRdMiss: 39, framesDrawn: 500, errorKinds: noise };
    const broken = errorKinds([
        "ERROR: The transform's origin and target can't be equal.",
        'ERROR: Parameter "uniform_set" is null.',
        '   at: draw_list_draw (servers/rendering/rendering_device.cpp:6590)',
        '   at: draw_list_draw (servers/rendering/rendering_device.cpp:6591)',
    ]);

    assert.equal(broken.length, 3);
    const result = warmReloadResult(cold, { status: 'PASS', shaderRdMiss: 4, framesDrawn: 600, errorKinds: broken });
    assert.equal(result.status, 'FAIL');
    assert.match(result.reason, /logged 2 error\(s\) the cold load did not, first: ERROR: Parameter "uniform_set" is null\./);
    assert.equal(warmReloadResult(cold, { status: 'PASS', shaderRdMiss: 4, framesDrawn: 600, errorKinds: noise }).status, 'PASS');
});

test('a failed warm reload fails the scene', () => {
    const cold = { status: 'PASS', shaderRdMiss: 39, framesDrawn: 500, errorKinds: [] };
    const result = warmReloadResult(cold, { status: 'FAIL', shaderRdMiss: 0, blankCanvas: true });

    assert.equal(result.status, 'FAIL');
    assert.equal(result.blankCanvas, true);
    assert.match(result.reason, /the warm reload failed \(ShaderRD misses: cold 39, warm 0\)/);
});

test('a compositor capture cannot outlive the per-scene deadline', () => {
    assert.equal(compositorCaptureTimeout(180000, 179500), 500);
    assert.equal(compositorCaptureTimeout(180000, 180000), 0);
    assert.equal(compositorCaptureTimeout(180000, 180500), 0);
});

test('a dangling project autoload fails the export preflight', () => {
    const projectPath = mkdtempSync(join(tmpdir(), 'hogdot-scene-project-'));
    const projectContents = '[autoload]\nBenchmarkProfiler="*res://benchmark_profiler.gd"\n';

    try {
        assert.deepEqual(
            findMissingAutoloadTargets(projectPath, projectContents),
            [join(projectPath, 'benchmark_profiler.gd')],
        );

        writeFileSync(join(projectPath, 'benchmark_profiler.gd'), 'extends Node\n');
        assert.deepEqual(findMissingAutoloadTargets(projectPath, projectContents), []);
    } finally {
        rmSync(projectPath, { recursive: true, force: true });
    }
});

test('tracked benchmark projects have no dangling autoloads', () => {
    const config = JSON.parse(readFileSync(join(testDirectory, 'scenes.json'), 'utf8'));
    const trackedBenchmarks = config.scenes.filter(scene => scene.id.startsWith('benchmark_'));

    for (const scene of trackedBenchmarks) {
        const projectPath = resolve(testDirectory, scene.path);
        const projectContents = readFileSync(join(projectPath, 'project.godot'), 'utf8');
        assert.deepEqual(findMissingAutoloadTargets(projectPath, projectContents), [], scene.id);
    }
});

test('heavy hosted scenes require explicit smoke profiles before capture', () => {
    const config = JSON.parse(readFileSync(join(testDirectory, 'scenes.json'), 'utf8'));
    const expectations = {
        benchmark_postfx: {
            injection: 'postfx_viewports: 2, postfx_size: 256',
            marker: '[SCENE-SMOKE] postfx viewports=2 size=256',
        },
        benchmark_batching: {
            injection: 'batching_meshes: 5000',
            marker: '[SCENE-SMOKE] batching meshes=5000 materials=10',
        },
    };

    for (const [sceneId, expectation] of Object.entries(expectations)) {
        const scene = config.scenes.find(candidate => candidate.id === sceneId);
        assert.ok(scene.capture_delay_ms >= 30000, sceneId);
        assert.ok(scene.capture_delay_ms < 180000, sceneId);
        assert.match(scene.inject_script, new RegExp(expectation.injection));
        assert.deepEqual(scene.pass_patterns, [expectation.marker]);
    }
});
