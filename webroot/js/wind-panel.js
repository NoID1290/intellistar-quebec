function windHighlights(cities, metric) {
    const speed = value => Math.round(metric ? value : value / 1.609344);
    const unit = metric ? ' km/h' : ' mph';
    const gust = c => c.windGusts > c.windSpeed ? c.windGusts : 0;
    const ranked = cities.filter(c => !c.estimated && Number.isFinite(c.windSpeed))
        .sort((a, b) => gust(b) - gust(a) || b.windSpeed - a.windSpeed).slice(0, 6);
    const first = ranked[0];
    const summary = first
        ? `${gust(first) ? 'Rafales' : 'Vent'} jusqu’à ${speed(gust(first) || first.windSpeed)}${unit} à ${first.name}`
        : 'Données de vent indisponibles';
    return {
        summary,
        heading: first && gust(first) ? 'RAFALES MAXIMALES' : 'VENTS SOUTENUS',
        limit: `${speed(80)}+${unit}`,
        rows: ranked.map(c => ({
            name: c.name,
            value: `${speed(c.windSpeed)}${unit}` + (c.windGusts > c.windSpeed ? ` · Raf. ${speed(c.windGusts)}` : '')
        }))
    };
}

function renderWindPanel(map, region, cities, metric) {
    const doc = map.ownerDocument;
    const data = windHighlights(cities, metric);
    let panel = map.querySelector('.wind-panel');
    if (!panel) {
        panel = doc.createElement('aside');
        panel.className = 'wind-panel';
        panel.hidden = true;
        panel.innerHTML = `
            <header>MÉTÉO · EN DIRECT<strong>CHAMP DES VENTS</strong><span></span></header>
            <section><b></b><ol></ol></section>
            <p></p>
            <footer>ÉCHELLE DES VENTS<div></div>
                <small>Calme<span>Modéré</span><span>Fort</span><span></span></small>
            </footer>`;
        map.append(panel);
    }
    panel.querySelector('header span').textContent = region || 'Québec régional';
    panel.querySelector('b').textContent = data.heading;
    panel.querySelector('section').hidden = !data.rows.length;
    panel.querySelector('ol').replaceChildren(...data.rows.map(row => {
        const item = doc.createElement('li');
        const name = doc.createElement('span');
        name.textContent = row.name;
        const value = doc.createElement('strong');
        value.textContent = row.value;
        item.append(name, value);
        return item;
    }));
    panel.querySelector('p').textContent = data.summary;
    panel.querySelector('small span:last-child').textContent = data.limit;
}

if (typeof module !== 'undefined') module.exports = { windHighlights };
