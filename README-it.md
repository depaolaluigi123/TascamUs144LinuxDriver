# Driver ALSA per TASCAM US-144 (Linux)

Driver kernel ALSA (`snd-usb-us144`) per la scheda audio USB **TASCAM US-144**
(`0644:800f`). Supporta in teoria anche la US-144MKII (`0644:8020`), ma su quella non è testato.
Funziona con ALSA nativo, quindi la scheda è usabile:

- in tutto il sistema tramite PipeWire / PulseAudio (uscita e ingresso stereo);
- direttamente da `aplay`/`arecord` e da DAW come **REAPER con backend ALSA**,
  **senza JACK** (REAPER è il software usato per i test con DAW).

## Caratteristiche

| | |
|---|---|
| Frequenze | 44.1, 48, 88.2, 96 kHz |
| Formati | S16_LE, S24_3LE, S32_LE (uguali per ingresso e uscita) |
| Canali | 2 o 4, sia in riproduzione che in registrazione |
| Full duplex | sì, le due direzioni sono vincolate alla stessa frequenza |
| Solo registrazione | sì, non serve avviare la riproduzione |

Mappatura dei canali:

- **Registrazione**: canali 1/2 = LINE IN L / R (3/4 dovrebbero essere l'ingresso digitale S/PDIF, non verificato).
  Con 2 canali si ottengono 1/2 (parametro `stereo_capture_ch=2` per usare 3/4).
- **Riproduzione**: con 2 canali L/R vanno sulle uscite 1/2 e vengono duplicati su 3/4
  (`stereo_playback_dup=0` per disattivare la duplicazione).

## Perché un nuovo driver

Il protocollo USB (sequenza di init, registri della frequenza, flusso isocrono
con endpoint di feedback, formato bit-interleaved della registrazione) viene dal
driver [us144mkii](https://github.com/serifpersia/us144mkii) di Šerif Rami.
Quel driver funziona bene solo con JACK. Le cause principali e come sono state risolte:

1. La scheda invia dati di registrazione solo mentre l'host trasmette il flusso
   isocrono di uscita. Il vecchio driver lo avviava solo con la riproduzione, per
   cui un programma che registra e basta non riceveva nulla. Qui un unico
   "motore" fa girare uscita, feedback e registrazione appena una delle due
   direzioni è preparata, e invia silenzio se nessuno sta riproducendo.
2. Riproduzione e registrazione offrivano formati diversi (S24_3LE contro S32_LE),
   per cui un programma che apre `hw:` con lo stesso formato nei due versi falliva.
   Ora entrambi i versi offrono gli stessi formati e la conversione avviene nel driver.
3. Aprire le due direzioni a frequenze diverse restituiva `EBUSY`. Ora una regola
   hw_params vincola la seconda direzione alla frequenza della prima.
4. Gli URB girano in continuo da `prepare` a `hw_free`, quindi start/stop/pausa
   sono solo un flag e non creano glitch.
5. I pochi frame non validi che la scheda invia subito dopo l'avvio vengono scartati.
6. Il ritmo dei pacchetti in uscita è agganciato in fase al feedback della scheda: il
   driver conta i frame che la scheda dichiara di aver consumato e corregge in continuo
   lo scostamento, così il buffer interno della scheda resta a livello costante
   (senza aggancio oscillava di circa 2,5 ms). Si disattiva con `phase_lock=0`.
7. Al cambio di frequenza le interfacce vengono riportate in alt 0, come fa il driver
   Windows. Se la scheda smette comunque di rispondere (succede sempre quando si lascia
   88.2 kHz), il driver la resetta via USB e la reinizializza da solo.
8. **Latenza di avvio della riproduzione** (`start_delay_us`, predefinita 2000 µs e al
   massimo 3/4 di periodo): all'avvio l'uscita invia alcuni frame di silenzio prima di
   consumare il buffer. REAPER (come i loop in stile JACK) scrive un periodo di uscita
   ogni volta che arriva un periodo di ingresso, e con `start_threshold=1` l'uscita
   parte in quel momento. Il margine è quindi solo quanto l'ingresso arriva in anticipo
   sull'uscita. Con questa scheda l'ingresso arriva leggermente dopo (via USB bulk),
   così il margine era zero: xrun e riavvii continui dell'uscita, cioè audio a scatti
   che "si assestava" e poi peggiorava di nuovo. Con il ritardo di avvio, misurato in
   loopback, non ci sono più xrun a block size 64, 128, 256 e 1024.
9. La registrazione usa trasferimenti da 512 byte (8 frame) invece di 2048, così i dati
   di ingresso arrivano al programma con meno ritardo.

Il feedback (endpoint 0x81) è stato verificato sull'hardware: ogni pacchetto da
3 byte contiene tre volte lo stesso valore, cioè i frame consumati
nell'ultimo millisecondo (44/45 a 44.1 kHz, 48 a 48 kHz, 88/89 a 88.2 kHz, 96 a 96 kHz).

## Requisiti

```bash
sudo apt install build-essential dkms linux-headers-$(uname -r)
```

La scheda deve essere collegata a una porta USB 2.0 (high speed).

## Installazione permanente (DKMS)

```bash
./install.sh
```

Lo script:

- copia i sorgenti in `/usr/src/snd-usb-us144-1.0`;
- compila e installa con DKMS, quindi il modulo viene ricompilato a ogni aggiornamento del kernel;
- mette in blacklist `snd_usb_us122l` e `snd_usb_us144mkii`, che altrimenti si prenderebbero la scheda;
- carica il driver.

Per rimuoverlo usa `./uninstall.sh`.

## Prova senza installare

Puoi provare il driver prima di installarlo: viene caricato solo fino al prossimo
riavvio e il sistema non viene modificato.

Collega la US-144, chiudi i programmi che la usano (per esempio Reaper) e usa:

```bash
./load-module.sh
```

Lo script compila il driver, mette in pausa WirePlumber, scarica i driver che
occupano la scheda, carica `snd-usb-us144.ko` e riavvia WirePlumber. Alla fine
mostra le schede ALSA: la US-144 deve comparire come `US144`. Se il caricamento
non riesce, WirePlumber viene riavviato lo stesso.

Per scaricare il driver di prova usa:

```bash
./unload-module.sh
```

Lo script mette in pausa WirePlumber, scarica `snd_usb_us144` e riavvia
WirePlumber. In alternativa riavvia il computer.
Se il driver ti soddisfa, installalo in modo permanente con `./install.sh`.

## Uso

```bash
aplay -l                                    # la scheda compare come "US144"
arecord -D hw:US144 -f S24_3LE -c 2 -r 48000 prova.wav
aplay   -D hw:US144 file.wav
```

**REAPER**: *Preferences → Audio → Device*

REAPER è il software DAW usato dall'autore: i test con DAW sono stati fatti su REAPER
con backend ALSA.

- Audio system: `ALSA`
- Input/Output device: `hw:US144`
- Frequenza 44100–96000
- Block size minimo 32; con valori bassi servono i privilegi real-time per Reaper (gruppo `audio`)

Se l'audio si blocca per un attimo e riparte (xrun), controlla due cose:

1. **Priorità real-time.** Con `alsa_rtprio=99` in `~/.config/REAPER/reaper.ini`
   Reaper non ottiene il real-time, perché il limite tipico del gruppo `audio` è 95.
   Il thread audio gira allora come un processo normale. Imposta un valore ≤ 95,
   per esempio `alsa_rtprio=90`, con Reaper chiuso.
2. **Numero di periodi.** Con 2 periodi il margine è un solo blocco. Una pausa del
   sistema di qualche millisecondo, che su questo PC è stata misurata fino a 4 ms anche
   per un thread real-time, basta a svuotarlo. In loopback a 48 kHz sono risultati
   senza xrun: block size 128 con 3 o 4 periodi, block size 64 con 4 periodi
   (`linux_audio_bufs` in `reaper.ini`). Block size 32 ha dato ancora xrun.

Testato in loopback (uscita della scheda collegata ai suoi ingressi) con REAPER su ALSA,
4 canali, 24 bit, 48 kHz, block size 64, 128, 256 e 1024: zero xrun e nessun glitch
nel tono registrato. Reaper con ALSA apre `hw:` in esclusiva: se PipeWire sta
usando la scheda, imposta il profilo della scheda su "Off" (o chiudi le altre app audio).

**PipeWire**: la scheda compare come *TASCAM US-144* con profilo "Stereo Output + Stereo Input".
Se la registrazione è muta, controlla il volume della sorgente:

```bash
pactl set-source-volume alsa_input.usb-TASCAM_US-144_no_serial_number-00.stereo-fallback 100%
```

**Interruzioni con PipeWire.** Con buffer piccoli (quantum 256 o meno), brevi pause
del sistema possono svuotare il buffer di riproduzione; succede anche con la scheda
audio integrata. Una regola di WirePlumber che tiene in coda nella US-144 512 frame in
più elimina gli xrun in riproduzione (misurato in loopback: nessuno in 40 s a quantum
256, contro 6 in 30 s senza la regola). Salvala come
`~/.config/wireplumber/main.lua.d/51-tascam-us144.lua` (WirePlumber 0.4):

```lua
table.insert(alsa_monitor.rules, {
  matches = { { { "node.name", "matches", "alsa_*.usb-TASCAM_US-144*" } } },
  apply_properties = { ["api.alsa.headroom"] = 512 },
})
```

poi esegui `systemctl --user restart wireplumber`. Aggiunge circa 10 ms di latenza
solo all'audio di sistema; REAPER su ALSA non ne è influenzato.

**Buffer size del sistema (quantum di PipeWire).** Per cambiarlo fino al prossimo riavvio:

```bash
pw-metadata -n settings 0 clock.force-quantum 512    # 0 = torna automatico
```

Per renderlo permanente crea `~/.config/pipewire/pipewire.conf.d/10-quantum.conf`:

```
context.properties = {
    default.clock.quantum     = 1024
    default.clock.min-quantum = 256
    default.clock.max-quantum = 2048
}
```

ed esegui `systemctl --user restart pipewire pipewire-pulse wireplumber`.
`quantum` è il buffer predefinito; `min-quantum` è il più piccolo che le applicazioni
possono richiedere.

## Mixer (routing del pannello di controllo)

Come nel pannello di controllo Windows, il routing è fatto dal driver. I controlli
compaiono in `alsamixer -c US144` (tasto F5 per vederli tutti) o con `amixer -c US144`:

| Controllo | Valori | Predefinito |
|---|---|---|
| Line Playback Source | Playback 1-2 / Playback 3-4 | Playback 1-2 |
| Digital Playback Source | Playback 1-2 / Playback 3-4 | Playback 3-4 |
| Ch1/2 Capture Source | Analog In / Digital In | Analog In |
| Ch3/4 Capture Source | Analog In / Digital In | Digital In |
| Sample Rate | sola lettura | frequenza attiva |

- *Line* sono le uscite analogiche e le cuffie, *Digital* l'uscita digitale.
- In riproduzione stereo non esiste una coppia 3-4: con `stereo_playback_dup=1`
  (predefinito) riceve di nuovo L/R, altrimenti silenzio.
- In registrazione stereo si usa solo *Ch1/2 Capture Source*.

Esempio:

```bash
amixer -c US144 sset 'Ch1/2 Capture Source' 'Digital In'
```

Il guadagno degli ingressi non è controllabile dal computer: le manopole agiscono
direttamente sul preamplificatore analogico.

## Diagnostica

Esegui in un terminale (non servono permessi di root):

```bash
cat /proc/asound/US144/us144
```

Per seguire i valori in tempo reale, aggiornati ogni secondo (Ctrl-C per uscire):

```bash
watch -n 1 cat /proc/asound/US144/us144
```

Mostra:

- la frequenza attiva;
- lo stato dei flussi;
- l'ultimo valore di feedback;
- i contatori di frame e di errori.

## Limiti noti

- MIDI IN/OUT non è implementato.
- Del pannello di controllo Windows mancano il formato dell'uscita digitale (S/PDIF o
  AES/EBU) e la sorgente del clock: richiedono comandi USB non ancora noti.
- Il livello dell'ingresso si regola solo con le manopole della scheda.
- Quando si lascia 88.2 kHz la scheda va resettata (in automatico): pausa di circa 1 s.

## Licenza e crediti

Distribuito sotto **GNU General Public License v2.0** (`GPL-2.0-only`): vedi [LICENSE](LICENSE).

- **Luigi De Paola**: questo driver ALSA.
- **Šerif Rami**: driver originale [us144mkii](https://github.com/serifpersia/us144mkii)
  (© 2025, GPL-2.0), da cui deriva il protocollo USB della scheda.

TASCAM e US-144 sono marchi dei rispettivi proprietari. Questo progetto non è affiliato
con TASCAM.
