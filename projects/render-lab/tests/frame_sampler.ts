import { Time } from "engine";

export default function(args: any, gameplay: any) {
    if (args.operation === "start") {
        if (gameplay.__frameSampler) throw new Error("A frame sampler already exists");
        const original = gameplay.Update;
        const state = { values: [] as number[], elapsed: 0, skip: 2, done: false,
            error: "", firstWall: 0, lastWall: 0, clampedFrames: 0, original };
        gameplay.__frameSampler = state;
        gameplay.Update = function() {
            const currentWall = Date.now();
            const previousWall = state.lastWall;
            state.lastWall = currentWall;
            original.call(gameplay);
            if (state.skip > 0) { --state.skip; return; }
            const gameplayMs = Time.deltaTime * 1000;
            const wallMs = currentWall - previousWall;
            if (!Number.isFinite(gameplayMs) || gameplayMs <= 0 || wallMs < 0) {
                state.error = "Invalid gameplay frame interval";
                state.done = true;
                gameplay.Update = original;
                return;
            }
            // The host clamps simulation intervals at 100 ms. Preserve the
            // wall interval for those frames and keep native precision otherwise.
            const clamped = gameplayMs >= 100;
            const milliseconds = clamped ? Math.max(gameplayMs, wallMs) : gameplayMs;
            if (clamped) ++state.clampedFrames;
            if (state.firstWall === 0) state.firstWall = previousWall;
            state.values.push(milliseconds);
            state.elapsed += milliseconds;
            if (state.elapsed >= args.seconds * 1000) {
                state.done = true;
                gameplay.Update = original;
            }
        };
        return { started: true };
    }
    const state = gameplay.__frameSampler;
    if (args.operation === "cancel") {
        if (state) gameplay.Update = state.original;
        delete gameplay.__frameSampler;
        return { released: true };
    }
    if (!state) throw new Error("No frame sampler exists");
    return { done: state.done, error: state.error, frames: state.values,
        firstWallMs: state.firstWall, lastWallMs: state.lastWall, elapsedMs: state.elapsed,
        clampedFrames: state.clampedFrames };
}
