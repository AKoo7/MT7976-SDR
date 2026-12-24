// Choosing a view applies at once: its width follows from it, so the page's separate rate and Apply are hidden.
const $ = (id) => document.getElementById(id), WIDTH = {0: '40', 1: '84', 2: '40', 3: '665'};
$('band').addEventListener('change', () => {
    $('rate').querySelector(`button[data-v="${WIDTH[$('band').value]}"]`).click();
    $('configure').click();
});
// Each view has its own noise level: set the levels once when the view changes, after a few of its frames.
let shown = null, from = 0;
setInterval(() => {
    const band = w1700k.status?.controller?.state?.radio?.band;
    if (band === undefined || !w1700k.status.running) return;
    if (band !== shown) { shown = band; from = w1700k.stats.shown; }
    else if (from !== null && w1700k.stats.shown >= from + 4) { from = null; $('auto-levels').click(); }
}, 250);
