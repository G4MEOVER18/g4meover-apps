#include "cli_control.h"

#include <furi.h>
#include <cli/cli.h> // Kompat-Header: RECORD_CLI liefert CliRegistry*
#include <toolbox/pipe.h>
#include <toolbox/cli/cli_registry.h>
#include <toolbox/cli/shell/cli_shell.h>

// Oeffentliche Schnittstelle (unveraendert): die App schreibt Nutzereingaben in
// cli_rx_stream und liest CLI-Ausgaben aus cli_tx_stream.
FuriStreamBuffer* cli_tx_stream = NULL;
FuriStreamBuffer* cli_rx_stream = NULL;

// G4MEOVER-Port (mntm-012, API 87.1): der alte Session-Hijack (cli_session_open/
// close, cli_vcp, CliCommandTree) existiert nicht mehr. Ersatz: eine private
// cli_shell auf einer eigenen Pipe. Eine Pump-Bridge shuttelt Bytes zwischen der
// App-Seite der Pipe und den zwei Stream-Buffern. Die echte USB-CLI bleibt unberuehrt.
static CliShell* shell = NULL;
static PipeSide* app_side = NULL; // Alice-Seite (App)
static PipeSide* shell_side = NULL; // Bob-Seite (Shell) — muss selbst freigegeben werden
static FuriThread* pump_thread = NULL;
static volatile bool pump_running = false;

// cli_shell erzwingt einen Nicht-NULL-motd (furi_check in cli_shell_alloc).
static void cli_bridge_motd(void* context) {
    UNUSED(context);
    printf("G4MEOVER CLI\r\n");
}

static int32_t pump(void* context) {
    UNUSED(context);
    uint8_t buf[64];
    while(pump_running) {
        // Nutzereingabe -> Shell
        size_t n = furi_stream_buffer_receive(cli_rx_stream, buf, sizeof(buf), 20);
        if(n > 0) pipe_send(app_side, buf, n);

        // Shell-Ausgabe -> App
        size_t avail = pipe_bytes_available(app_side);
        while(avail > 0) {
            size_t chunk = avail > sizeof(buf) ? sizeof(buf) : avail;
            size_t m = pipe_receive(app_side, buf, chunk);
            if(m == 0) break;
            furi_stream_buffer_send(cli_tx_stream, buf, m, FuriWaitForever);
            avail -= m;
        }
    }
    return 0;
}

void clicontrol_hijack(size_t tx_size, size_t rx_size) {
    if(cli_rx_stream != NULL && cli_tx_stream != NULL) {
        return;
    }

    cli_rx_stream = furi_stream_buffer_alloc(rx_size, 1);
    cli_tx_stream = furi_stream_buffer_alloc(tx_size, 1);

    // Globale Command-Registry (enthaelt alle registrierten CLI-Befehle)
    CliRegistry* registry = furi_record_open(RECORD_CLI);

    // Bidirektionale Pipe: Alice = App, Bob = Shell
    PipeSideBundle bundle = pipe_alloc(512, 1);
    app_side = bundle.alices_side;
    shell_side = bundle.bobs_side;
    shell = cli_shell_alloc(cli_bridge_motd, NULL, shell_side, registry, NULL);

    furi_record_close(RECORD_CLI);

    // Pump-Bridge starten, dann Shell (laeuft in eigenem Thread)
    pump_running = true;
    pump_thread = furi_thread_alloc_ex("CliBridgePump", 2048, pump, NULL);
    furi_thread_start(pump_thread);

    cli_shell_start(shell);
}

void clicontrol_unhijack(bool persist) {
    UNUSED(persist);
    if(cli_rx_stream == NULL && cli_tx_stream == NULL) {
        return;
    }

    // Pump stoppen und einsammeln
    pump_running = false;
    if(pump_thread) {
        furi_thread_join(pump_thread);
        furi_thread_free(pump_thread);
        pump_thread = NULL;
    }

    // Reihenfolge exakt wie Firmware-Referenz cli_vcp.c: erst die EIGENE Pipe-Seite
    // freigeben (bricht die Pipe -> Shell-Thread verlaesst pipe_receive), dann Shell
    // joinen + freigeben, zuletzt die Shell-Pipe-Seite (cli_shell_free tut das nicht).
    if(app_side) {
        pipe_free(app_side);
        app_side = NULL;
    }
    if(shell) {
        cli_shell_join(shell);
        cli_shell_free(shell);
        shell = NULL;
    }
    if(shell_side) {
        pipe_free(shell_side);
        shell_side = NULL;
    }

    furi_stream_buffer_free(cli_rx_stream);
    furi_stream_buffer_free(cli_tx_stream);
    cli_rx_stream = NULL;
    cli_tx_stream = NULL;
}
