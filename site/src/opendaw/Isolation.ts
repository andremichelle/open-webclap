import {Promises} from "@opendaw/lib-runtime"

// Static hosts send no COOP/COEP headers. The service worker adds them, but only to loads it already
// controls, so the first visit registers it and reloads once it is actually in charge.
export namespace Isolation {
    // A hard refresh bypasses the worker and costs a reload every time, so each isolated load clears the count.
    // Not in sessionStorage: Chrome runs isolated pages in another process, which does not see the clearing.
    const Attempts = "coi-attempts"
    // Two reloads at most: enough for a worker that needs a second navigation to take over, few enough that
    // a host which simply cannot be isolated ends on a message instead of cycling.
    const MaxAttempts = 2
    const ClaimTimeoutMs = 4_000

    export const recover = async (): Promise<boolean> => {
        if (crossOriginIsolated) {
            localStorage.removeItem(Attempts)
            return true
        }
        if (!("serviceWorker" in navigator)) {return false}
        const attempts = parseInt(localStorage.getItem(Attempts) ?? "0", 10) || 0
        if (attempts >= MaxAttempts) {
            localStorage.removeItem(Attempts)
            return false
        }
        const {status} = await Promises.tryCatch(navigator.serviceWorker.register("./coi-sw.js", {scope: "./"}))
        if (status === "rejected") {return false}
        // register() only promises that the registration exists: the worker can still be installing, and a
        // reload racing it is served without the headers again, which used to strand the page for good.
        await awaitController()
        localStorage.setItem(Attempts, String(attempts + 1))
        location.reload()
        // Never settles: the page is leaving and must not show the message of one that gave up.
        return new Promise<boolean>(() => {})
    }

    // Settles once the worker controls this page. It gives up after a timeout rather than hanging on a
    // promise that may never resolve: reloading is still the best move, it just might cost one more attempt.
    const awaitController = (): Promise<unknown> => {
        if (navigator.serviceWorker.controller !== null) {return Promise.resolve()}
        return Promise.race([
            navigator.serviceWorker.ready.then(({active}) => {
                if (navigator.serviceWorker.controller !== null) {return}
                return new Promise(resolve => {
                    navigator.serviceWorker.addEventListener("controllerchange", resolve, {once: true})
                    active?.postMessage("claim")
                })
            }),
            new Promise(resolve => setTimeout(resolve, ClaimTimeoutMs))
        ])
    }
}
