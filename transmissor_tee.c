/* Q09a - Uma captura, varios destinos (tee): previa local + rede RTP + gravacao em arquivo.
 *
 *                                         .-> queue ! videoconvert ! autovideosink       (previa)
 * fonte ! videoconvert ! videoscale ! videorate ! capsfilter ! timeoverlay ! tee
 *                                         |-> queue ! x264enc ! rtph264pay ! udpsink     (rede)
 *                                         '-> [queue ! videoconvert ! x264enc ! h264parse
 *                                              ! matroskamux/mp4mux/mpegtsmux ! filesink]  (gravacao)
 *
 * A gravacao pode existir desde o inicio (--gravar arq.mkv) ou ser ligada/desligada em
 * tempo real pelo teclado: g = grava em arquivo novo com data/hora, s = para, q = sai.
 * Ctrl+C, q e --duracao mandam EOS: o muxer escreve o final do arquivo antes de sair.
 *
 * Compilar: gcc -Wall -Wextra transmissor_tee.c -o transmissor_tee $(pkg-config --cflags --libs gstreamer-1.0)
 * Exemplo:  ./transmissor_tee --host 127.0.0.1 --porta 5000 --gravar aula.mkv
 */
#include <gst/gst.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

typedef struct Gravacao Gravacao;

typedef struct {
    GMainLoop  *loop;
    GstElement *pipeline;
    GstElement *tee;
    Gravacao   *gravacao;         
    gchar      *formato;
    gchar      *prefixo;
    gint        bitrate_gravacao;
    gint        fps;
    guint       num_ramos;
    gboolean    eos_enviado;
} App;

struct Gravacao {
    App        *app;
    GstElement *ramo;              /* GstBin: queue ! ... ! filesink, com ghost pad "sink" */
    GstPad     *pad_tee;           /* pad pedido ao tee (src_%u) */
    gchar      *arquivo;
    gboolean    parando;
};

typedef struct {
    App   *app;
    gchar *texto;
} Comando;

static volatile sig_atomic_t encerrar_solicitado = 0;

static void ao_receber_sinal(int sig)
{
    (void)sig;
    encerrar_solicitado = 1;
}

static GstElement *criar(const char *fabrica, const char *nome)
{
    GstElement *e = gst_element_factory_make(fabrica, nome);
    if (e == NULL)
        g_printerr("ERRO: elemento '%s' nao encontrado. Confira a instalacao "
                   "dos plugins do GStreamer.\n", fabrica);
    return e;
}

static gboolean forcar_saida(gpointer dados)
{
    App *app = dados;
    g_print("EOS nao chegou a tempo. Saindo mesmo assim.\n");
    fflush(stdout);
    g_main_loop_quit(app->loop);
    return G_SOURCE_REMOVE;
}

/* Envia EOS (fecha os arquivos direito) e espera a mensagem EOS no bus; 3 s no maximo */
static void encerrar(App *app)
{
    if (app->eos_enviado) {
        g_main_loop_quit(app->loop);
        return;
    }
    app->eos_enviado = TRUE;
    gst_element_send_event(app->pipeline, gst_event_new_eos());
    g_timeout_add_seconds(3, forcar_saida, app);
}

static gboolean verificar_encerramento(gpointer dados)
{
    App *app = dados;
    if (encerrar_solicitado) {
        encerrar_solicitado = 0;
        g_print("\nEncerrando (enviando EOS para finalizar a gravacao)...\n");
        fflush(stdout);
        encerrar(app);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean encerrar_por_tempo(gpointer dados)
{
    App *app = dados;
    g_print("\nDuracao maxima atingida. Encerrando (EOS)...\n");
    fflush(stdout);
    encerrar(app);
    return G_SOURCE_REMOVE;
}

static const char *muxer_por_extensao(const char *arquivo)
{
    if (g_str_has_suffix(arquivo, ".mkv"))
        return "matroskamux";
    if (g_str_has_suffix(arquivo, ".mp4") || g_str_has_suffix(arquivo, ".mov"))
        return "mp4mux";
    if (g_str_has_suffix(arquivo, ".ts"))
        return "mpegtsmux";
    return NULL;
}

static void imprimir_tamanho(const char *arquivo)
{
    GStatBuf info;
    if (g_stat(arquivo, &info) == 0)
        g_print("Gravacao finalizada: %s (%.1f KB)\n", arquivo, info.st_size / 1024.0);
    else
        g_print("Gravacao finalizada: %s (arquivo nao encontrado!)\n", arquivo);
    fflush(stdout);
}

/* Primeiro buffer que entra no ramo: desloca o tempo para o arquivo comecar em 0 s */
static GstPadProbeReturn sonda_inicio_gravacao(GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
    Gravacao *g = dados;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    GstClockTime ts = GST_BUFFER_DTS_OR_PTS(buf);
    GstEvent *ev = gst_pad_get_sticky_event(pad, GST_EVENT_SEGMENT, 0);

    if (ev != NULL && GST_CLOCK_TIME_IS_VALID(ts)) {
        const GstSegment *seg;
        gst_event_parse_segment(ev, &seg);
        GstClockTime rt = gst_segment_to_running_time(seg, GST_FORMAT_TIME, ts);
        if (GST_CLOCK_TIME_IS_VALID(rt))
            gst_pad_set_offset(pad, -(gint64)rt);
    }
    if (ev != NULL)
        gst_event_unref(ev);
    g_print("Gravando em %s ...\n", g->arquivo);
    fflush(stdout);
    return GST_PAD_PROBE_REMOVE;
}


static gboolean finalizar_gravacao(gpointer dados)
{
    Gravacao *g = dados;
    App *app = g->app;

    gst_element_set_state(g->ramo, GST_STATE_NULL);
    gst_bin_remove(GST_BIN(app->pipeline), g->ramo);
    gst_element_release_request_pad(app->tee, g->pad_tee);
    gst_object_unref(g->pad_tee);
    imprimir_tamanho(g->arquivo);

    if (app->gravacao == g)
        app->gravacao = NULL;
    g_free(g->arquivo);
    g_free(g);
    return G_SOURCE_REMOVE;
}

/* EOS chegando no filesink: o muxer ja escreveu o fim do arquivo */
static GstPadProbeReturn sonda_eos_arquivo(GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
    Gravacao *g = dados;
    (void)pad;

    if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) != GST_EVENT_EOS)
        return GST_PAD_PROBE_OK;
    if (!g->parando)
        return GST_PAD_PROBE_OK;   
    g_idle_add(finalizar_gravacao, g);
    return GST_PAD_PROBE_DROP;     
}

static GstPadProbeReturn sonda_desligar_ramo(GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
    Gravacao *g = dados;
    (void)info;

    GstPad *entrada = gst_element_get_static_pad(g->ramo, "sink");
    gst_pad_unlink(pad, entrada);
    gst_pad_send_event(entrada, gst_event_new_eos());
    gst_object_unref(entrada);
    return GST_PAD_PROBE_REMOVE;
}

/* Cria o ramo queue ! videoconvert ! x264enc ! h264parse ! mux ! filesink e liga ao tee.
 * Funciona antes do PLAYING (--gravar) e com a pipeline rodando (tecla g). */
static gboolean iniciar_gravacao(App *app, const char *arquivo)
{
    const char *fab_mux = muxer_por_extensao(arquivo);
    if (app->gravacao != NULL) {
        g_print("Ja esta gravando em %s (use s para parar).\n", app->gravacao->arquivo);
        return FALSE;
    }
    if (fab_mux == NULL) {
        g_printerr("ERRO: extensao de '%s' nao suportada (use .mkv, .mp4 ou .ts).\n", arquivo);
        return FALSE;
    }

    gchar *nome = g_strdup_printf("gravacao-%u", ++app->num_ramos);
    GstElement *ramo  = gst_bin_new(nome);
    g_free(nome);
    GstElement *fila  = criar("queue", NULL);
    GstElement *conv  = criar("videoconvert", NULL);
    GstElement *enc   = criar("x264enc", NULL);
    GstElement *parse = criar("h264parse", NULL);
    GstElement *mux   = criar(fab_mux, NULL);
    GstElement *saida = criar("filesink", NULL);
    if (!fila || !conv || !enc || !parse || !mux || !saida) {
        gst_object_unref(ramo);
        return FALSE;
    }

    g_object_set(enc, "bitrate", (guint)app->bitrate_gravacao, "key-int-max", (guint)app->fps,
                 NULL);
    gst_util_set_object_arg(G_OBJECT(enc), "tune", "zerolatency");
    gst_util_set_object_arg(G_OBJECT(enc), "speed-preset", "ultrafast");
    g_object_set(saida, "location", arquivo, "async", FALSE, NULL);

    gst_bin_add_many(GST_BIN(ramo), fila, conv, enc, parse, mux, saida, NULL);
    if (!gst_element_link_many(fila, conv, enc, parse, mux, saida, NULL)) {
        g_printerr("ERRO: nao foi possivel ligar o ramo de gravacao.\n");
        gst_object_unref(ramo);
        return FALSE;
    }
    GstPad *alvo = gst_element_get_static_pad(fila, "sink");
    gst_element_add_pad(ramo, gst_ghost_pad_new("sink", alvo));
    gst_object_unref(alvo);

    Gravacao *g = g_new0(Gravacao, 1);
    g->app = app;
    g->ramo = ramo;
    g->arquivo = g_strdup(arquivo);

    GstPad *pad = gst_element_get_static_pad(saida, "sink");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, sonda_eos_arquivo, g, NULL);
    gst_object_unref(pad);

    gst_bin_add(GST_BIN(app->pipeline), ramo);
    gst_element_sync_state_with_parent(ramo);
    g->pad_tee = gst_element_request_pad_simple(app->tee, "src_%u");
    gst_pad_add_probe(g->pad_tee, GST_PAD_PROBE_TYPE_BUFFER, sonda_inicio_gravacao, g, NULL);
    pad = gst_element_get_static_pad(ramo, "sink");
    gst_pad_link(g->pad_tee, pad);
    gst_object_unref(pad);

    app->gravacao = g;
    return TRUE;
}

static void parar_gravacao(App *app)
{
    Gravacao *g = app->gravacao;
    if (g == NULL || g->parando) {
        g_print("Nao ha gravacao em andamento.\n");
        return;
    }
    g->parando = TRUE;
    app->gravacao = NULL;
    g_print("Parando a gravacao de %s ...\n", g->arquivo);
    gst_pad_add_probe(g->pad_tee, GST_PAD_PROBE_TYPE_IDLE, sonda_desligar_ramo, g, NULL);
}

static gchar *nome_com_data(App *app)
{
    GDateTime *agora = g_date_time_new_now_local();
    gchar *data = g_date_time_format(agora, "%Y%m%d_%H%M%S");
    gchar *arquivo = g_strdup_printf("%s_%s.%s", app->prefixo, data, app->formato);
    for (int n = 2; g_file_test(arquivo, G_FILE_TEST_EXISTS); n++) {
        g_free(arquivo);
        arquivo = g_strdup_printf("%s_%s_%d.%s", app->prefixo, data, n, app->formato);
    }
    g_free(data);
    g_date_time_unref(agora);
    return arquivo;
}

static gboolean executar_comando(gpointer dados)
{
    Comando *cmd = dados;
    App *app = cmd->app;

    if (app->eos_enviado) {
    } else if (g_strcmp0(cmd->texto, "g") == 0) {
        gchar *arquivo = nome_com_data(app);
        iniciar_gravacao(app, arquivo);
        g_free(arquivo);
    } else if (g_strcmp0(cmd->texto, "s") == 0) {
        parar_gravacao(app);
    } else if (g_strcmp0(cmd->texto, "q") == 0) {
        g_print("Saindo (EOS)...\n");
        encerrar(app);
    } else if (cmd->texto[0] != '\0') {
        g_print("Comandos: g = gravar em arquivo novo, s = parar gravacao, q = sair\n");
    }
    fflush(stdout);
    g_free(cmd->texto);
    g_free(cmd);
    return G_SOURCE_REMOVE;
}

static gpointer ler_teclado(gpointer dados)
{
    char linha[256];
    while (fgets(linha, sizeof linha, stdin) != NULL) {
        Comando *cmd = g_new0(Comando, 1);
        cmd->app = dados;
        cmd->texto = g_strdup(g_strstrip(linha));
        g_idle_add(executar_comando, cmd);
    }
    return NULL;
}

static gboolean ao_receber_mensagem(GstBus *bus, GstMessage *msg, gpointer dados)
{
    App *app = dados;
    (void)bus;

    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
        GError *erro;
        gchar *detalhes;
        gst_message_parse_error(msg, &erro, &detalhes);
        g_printerr("ERRO em %s: %s\n", GST_OBJECT_NAME(msg->src), erro->message);
        g_error_free(erro);
        g_free(detalhes);
        g_main_loop_quit(app->loop);
        break;
    }
    case GST_MESSAGE_WARNING: {
        GError *erro;
        gchar *detalhes;
        gst_message_parse_warning(msg, &erro, &detalhes);
        g_printerr("AVISO em %s: %s\n", GST_OBJECT_NAME(msg->src), erro->message);
        g_error_free(erro);
        g_free(detalhes);
        break;
    }
    case GST_MESSAGE_LATENCY:
        gst_bin_recalculate_latency(GST_BIN(app->pipeline));
        break;
    case GST_MESSAGE_EOS:
        g_print("Fim do fluxo (EOS).\n");
        fflush(stdout);
        g_main_loop_quit(app->loop);
        break;
    default:
        break;
    }
    return TRUE;
}

int main(int argc, char *argv[])
{
    int status = 1;
    App app = { 0 };
    gchar   *host       = NULL;
    gint     porta      = 5000;
    gchar   *fonte      = NULL;
    gint     largura    = 640;
    gint     altura     = 360;
    gint     bitrate    = 500;
    gchar   *gravar     = NULL;
    gboolean sem_janela = FALSE;
    gboolean sem_rede   = FALSE;
    gint     duracao    = 0;
    app.fps = 30;
    app.bitrate_gravacao = 1000;

    GOptionContext *ctx = NULL;

    GOptionEntry opcoes[] = {
        { "host",      'H', 0, G_OPTION_ARG_STRING,   &host,
          "IP do receptor RTP (padrao 127.0.0.1)", "IP" },
        { "porta",     'p', 0, G_OPTION_ARG_INT,      &porta,
          "Porta UDP de destino (padrao 5000)", "N" },
        { "fonte",     'f', 0, G_OPTION_ARG_STRING,   &fonte,
          "teste (videotestsrc) ou webcam (autovideosrc) (padrao teste)", "TIPO" },
        { "largura",   'W', 0, G_OPTION_ARG_INT,      &largura,
          "Largura (padrao 640)", "PX" },
        { "altura",      0, 0, G_OPTION_ARG_INT,      &altura,
          "Altura (padrao 360)", "PX" },
        { "fps",         0, 0, G_OPTION_ARG_INT,      &app.fps,
          "Quadros por segundo (padrao 25)", "N" },
        { "bitrate",   'b', 0, G_OPTION_ARG_INT,      &bitrate,
          "kbps do H.264 enviado pela rede (padrao 500)", "KBPS" },
        { "bitrate-gravacao", 0, 0, G_OPTION_ARG_INT, &app.bitrate_gravacao,
          "kbps do H.264 gravado (padrao 1500)", "KBPS" },
        { "gravar",    'g', 0, G_OPTION_ARG_FILENAME, &gravar,
          "Grava desde o inicio neste arquivo (.mkv, .mp4 ou .ts)", "ARQ" },
        { "formato",     0, 0, G_OPTION_ARG_STRING,   &app.formato,
          "Container das gravacoes feitas com a tecla g: mkv, mp4 ou ts (padrao mkv)", "EXT" },
        { "prefixo",     0, 0, G_OPTION_ARG_STRING,   &app.prefixo,
          "Prefixo dos arquivos da tecla g (padrao gravacao)", "NOME" },
        { "sem-janela",  0, 0, G_OPTION_ARG_NONE,     &sem_janela,
          "Previa vai para fakesink (sem janela)", NULL },
        { "sem-rede",    0, 0, G_OPTION_ARG_NONE,     &sem_rede,
          "Nao cria o ramo de rede (so previa + gravacao)", NULL },
        { "duracao",   'd', 0, G_OPTION_ARG_INT,      &duracao,
          "Tempo maximo em segundos (0 = continuo)", "SEG" },
        { NULL, 0, 0, 0, NULL, NULL, NULL }
    };

    gst_init(&argc, &argv);

    ctx = g_option_context_new("- tee: previa + RTP + gravacao (teclas g/s/q)");
    g_option_context_add_main_entries(ctx, opcoes, NULL);
    GError *erro = NULL;
    if (!g_option_context_parse(ctx, &argc, &argv, &erro)) {
        g_printerr("ERRO nas opcoes: %s\n", erro->message);
        g_error_free(erro);
        goto cleanup;
    }
    if (host == NULL)
        host = g_strdup("127.0.0.1");
    if (fonte == NULL)
        fonte = g_strdup("teste");
    if (app.formato == NULL)
        app.formato = g_strdup("mkv");
    if (app.prefixo == NULL)
        app.prefixo = g_strdup("gravacao");

    gboolean webcam = strcmp(fonte, "webcam") == 0;
    gchar *teste_ext = g_strdup_printf("x.%s", app.formato);
    gboolean formato_ok = muxer_por_extensao(teste_ext) != NULL;
    g_free(teste_ext);
    if (porta < 1 || porta > 65535 || largura < 16 || altura < 16 || app.fps < 1 ||
        bitrate < 1 || app.bitrate_gravacao < 1 || duracao < 0 || !formato_ok ||
        (!webcam && strcmp(fonte, "teste") != 0)) {
        g_printerr("ERRO: opcoes invalidas. Use --help.\n");
        goto cleanup;
    }

    app.pipeline = gst_pipeline_new("transmissor-tee");
    GstElement *src    = webcam ? criar("autovideosrc", "fonte") : criar("videotestsrc", "fonte");
    GstElement *conv   = criar("videoconvert", "conversor");
    GstElement *escala = criar("videoscale", "escala");
    GstElement *taxa   = criar("videorate", "taxa");
    GstElement *filtro = criar("capsfilter", "formato");
    GstElement *relog  = criar("timeoverlay", "tempo");
    GstElement *tee    = criar("tee", "tee");
    GstElement *p_fila = criar("queue", "previa-fila");
    GstElement *p_conv = criar("videoconvert", "previa-conversor");
    GstElement *p_sink = sem_janela ? criar("fakesink", "previa") : criar("autovideosink", "previa");
    GstElement *r_fila = sem_rede ? NULL : criar("queue", "rede-fila");
    GstElement *r_enc  = sem_rede ? NULL : criar("x264enc", "rede-codificador");
    GstElement *r_pay  = sem_rede ? NULL : criar("rtph264pay", "rede-rtp");
    GstElement *r_udp  = sem_rede ? NULL : criar("udpsink", "rede-udp");

    if (!app.pipeline || !src || !conv || !escala || !taxa || !filtro || !relog || !tee ||
        !p_fila || !p_conv || !p_sink || (!sem_rede && (!r_fila || !r_enc || !r_pay || !r_udp)))
        goto cleanup;
    app.tee = tee;

    if (!webcam)
        g_object_set(src, "is-live", TRUE, "pattern", 18 /* ball */, NULL);
    gchar *caps_str = g_strdup_printf(
        "video/x-raw, format=I420, width=%d, height=%d, framerate=%d/1, pixel-aspect-ratio=1/1",
        largura, altura, app.fps);
    GstCaps *caps = gst_caps_from_string(caps_str);
    g_object_set(filtro, "caps", caps, NULL);
    gst_caps_unref(caps);
    g_free(caps_str);
    g_object_set(tee, "allow-not-linked", TRUE, NULL);
    g_object_set(p_sink, "sync", FALSE, NULL);

    gst_bin_add_many(GST_BIN(app.pipeline), src, conv, escala, taxa, filtro, relog, tee,
                     p_fila, p_conv, p_sink, NULL);
    gboolean ok = gst_element_link_many(src, conv, escala, taxa, filtro, relog, tee, NULL) &&
                  gst_element_link_many(tee, p_fila, p_conv, p_sink, NULL);
    if (!sem_rede) {
        g_object_set(r_enc, "bitrate", (guint)bitrate, "key-int-max", (guint)app.fps, NULL);
        gst_util_set_object_arg(G_OBJECT(r_enc), "tune", "zerolatency");
        gst_util_set_object_arg(G_OBJECT(r_enc), "speed-preset", "ultrafast");
        g_object_set(r_pay, "config-interval", 1, "pt", 96, NULL);
        g_object_set(r_udp, "host", host, "port", porta, "sync", FALSE, NULL);
        gst_bin_add_many(GST_BIN(app.pipeline), r_fila, r_enc, r_pay, r_udp, NULL);
        ok = ok && gst_element_link_many(tee, r_fila, r_enc, r_pay, r_udp, NULL);
    }
    if (!ok) {
        g_printerr("ERRO: nao foi possivel ligar os elementos.\n");
        goto cleanup;
    }
    if (gravar != NULL && !iniciar_gravacao(&app, gravar))
        goto cleanup;

    app.loop = g_main_loop_new(NULL, FALSE);
    GstBus *bus = gst_element_get_bus(app.pipeline);
    gst_bus_add_watch(bus, ao_receber_mensagem, &app);
    gst_object_unref(bus);

    signal(SIGINT, ao_receber_sinal);
#ifdef SIGTERM
    signal(SIGTERM, ao_receber_sinal);
#endif

    if (gst_element_set_state(app.pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        g_printerr("ERRO: a pipeline nao iniciou (webcam disponivel? arquivo gravavel?).\n");
        while (g_main_context_iteration(NULL, FALSE))
            ;
        goto cleanup;
    }

    g_print("tee: previa %s", sem_janela ? "(fakesink)" : "(janela)");
    if (!sem_rede)
        g_print(" + RTP H.264 %d kbps para %s:%d", bitrate, host, porta);
    if (gravar != NULL)
        g_print(" + gravacao em %s", gravar);
    if (duracao > 0)
        g_print("  [duracao=%d s]", duracao);
    g_print("\nComandos: g = gravar em arquivo novo (%s_<data>.%s), s = parar gravacao, q = sair "
            "(digite e tecle Enter). Ctrl+C encerra.\n", app.prefixo, app.formato);
    fflush(stdout);

    g_timeout_add(200, verificar_encerramento, &app);
    if (duracao > 0)
        g_timeout_add_seconds((guint)duracao, encerrar_por_tempo, &app);
    g_thread_unref(g_thread_new("teclado", ler_teclado, &app));

    g_main_loop_run(app.loop);
    status = 0;

cleanup:
    if (app.pipeline != NULL) {
        gst_element_set_state(app.pipeline, GST_STATE_NULL);
        gst_object_unref(app.pipeline);
    }
    if (app.gravacao != NULL) {
        imprimir_tamanho(app.gravacao->arquivo);
        gst_object_unref(app.gravacao->pad_tee);
        g_free(app.gravacao->arquivo);
        g_free(app.gravacao);
    }
    if (app.loop != NULL)
        g_main_loop_unref(app.loop);
    if (ctx != NULL)
        g_option_context_free(ctx);
    g_free(host);
    g_free(fonte);
    g_free(gravar);
    g_free(app.formato);
    g_free(app.prefixo);
    return status;
}
