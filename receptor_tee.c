/* Q09b - Recebe H.264/RTP, mostra na tela e grava o mesmo fluxo SEM recodificar (tee).
 *
 * udpsrc ! rtpjitterbuffer ! rtph264depay ! h264parse config-interval=-1 ! tee
 *     tee -> queue ! avdec_h264 ! videoconvert ! autovideosink                (exibir)
 *     tee -> [queue ! h264parse ! matroskamux/mp4mux/mpegtsmux ! filesink]   (gravar)
 *
 * O ramo de gravacao comeca sempre num keyframe (descarta quadros P ate o proximo IDR)
 * e tem o tempo deslocado para o arquivo comecar em 0 s.
 * Gravacao fixa com --gravar arq.mkv, ou pelo teclado: g = arquivo novo com data/hora,
 * s = para, q = sai. Ctrl+C, q e --duracao mandam EOS e esperam o arquivo ser fechado.
 *
 * Compilar: gcc -Wall -Wextra receptor_tee.c -o receptor_tee $(pkg-config --cflags --libs gstreamer-1.0)
 * Exemplo:  ./receptor_tee --endereco 127.0.0.1 --porta 5000 --gravar recebido.mkv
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
    Gravacao   *gravacao;          /* ramo de gravacao ativo (NULL = nao gravando) */
    gchar      *formato;
    gchar      *prefixo;
    guint       num_ramos;
    gboolean    eos_enviado;
    gint        quadros;           /* quadros decodificados (ramo de exibicao) */
} App;

struct Gravacao {
    App        *app;
    GstElement *ramo;              /* GstBin: queue ! h264parse ! mux ! filesink */
    GstPad     *pad_tee;
    gchar      *arquivo;
    gboolean    parando;
    guint       descartados;       /* quadros P descartados esperando o keyframe */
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

/* Descarta quadros ate o primeiro keyframe; nele, desloca o tempo para o arquivo
 * comecar em 0 s e remove a sonda. */
static GstPadProbeReturn sonda_inicio_gravacao(GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
    Gravacao *g = dados;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);

    if (GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)) {
        g->descartados++;
        return GST_PAD_PROBE_DROP;
    }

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
    g_print("Gravando em %s a partir de um keyframe (%u quadros P descartados antes) ...\n",
            g->arquivo, g->descartados);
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

static GstPadProbeReturn sonda_eos_arquivo(GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
    Gravacao *g = dados;
    (void)pad;

    if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) != GST_EVENT_EOS)
        return GST_PAD_PROBE_OK;
    if (!g->parando)
        return GST_PAD_PROBE_OK;   /* EOS da pipeline toda (saida): segue normal */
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

/* Ramo queue ! h264parse ! mux ! filesink (sem recodificar: grava o H.264 recebido) */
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
    GstElement *parse = criar("h264parse", NULL);
    GstElement *mux   = criar(fab_mux, NULL);
    GstElement *saida = criar("filesink", NULL);
    if (!fila || !parse || !mux || !saida) {
        gst_object_unref(ramo);
        return FALSE;
    }
    g_object_set(saida, "location", arquivo, "async", FALSE, NULL);

    gst_bin_add_many(GST_BIN(ramo), fila, parse, mux, saida, NULL);
    if (!gst_element_link_many(fila, parse, mux, saida, NULL)) {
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
    g_print("Gravacao pedida: %s (esperando o proximo keyframe)\n", arquivo);
    fflush(stdout);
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
        /* saindo: ignora comandos */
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

static GstPadProbeReturn sonda_quadros(GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
    (void)pad;
    (void)info;
    g_atomic_int_inc((gint *)dados);
    return GST_PAD_PROBE_OK;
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
    case GST_MESSAGE_ELEMENT:
        if (gst_message_has_name(msg, "GstUDPSrcTimeout")) {
            g_print("AVISO: nenhum pacote recebido ha 3 s (transmissor ativo? IP/porta?).\n");
            fflush(stdout);
        }
        break;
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
    gchar   *endereco   = NULL;
    gint     porta      = 5000;
    gint     latencia   = 200;
    gchar   *gravar     = NULL;
    gboolean sem_janela = FALSE;
    gint     duracao    = 0;

    GOptionContext *ctx = NULL;

    GOptionEntry opcoes[] = {
        { "porta",     'p', 0, G_OPTION_ARG_INT,      &porta,
          "Porta UDP de escuta (padrao 5000)", "N" },
        { "endereco",  'b', 0, G_OPTION_ARG_STRING,   &endereco,
          "IP local de escuta (padrao 0.0.0.0)", "IP" },
        { "latencia",  'l', 0, G_OPTION_ARG_INT,      &latencia,
          "Latencia do rtpjitterbuffer em ms (padrao 200)", "MS" },
        { "gravar",    'g', 0, G_OPTION_ARG_FILENAME, &gravar,
          "Grava desde o inicio neste arquivo (.mkv, .mp4 ou .ts)", "ARQ" },
        { "formato",     0, 0, G_OPTION_ARG_STRING,   &app.formato,
          "Container das gravacoes feitas com a tecla g: mkv, mp4 ou ts (padrao mkv)", "EXT" },
        { "prefixo",     0, 0, G_OPTION_ARG_STRING,   &app.prefixo,
          "Prefixo dos arquivos da tecla g (padrao recebido)", "NOME" },
        { "sem-janela",  0, 0, G_OPTION_ARG_NONE,     &sem_janela,
          "Exibe em fakesink (sem janela)", NULL },
        { "duracao",   'd', 0, G_OPTION_ARG_INT,      &duracao,
          "Tempo maximo em segundos (0 = continuo)", "SEG" },
        { NULL, 0, 0, 0, NULL, NULL, NULL }
    };

    gst_init(&argc, &argv);

    ctx = g_option_context_new("- recebe H.264/RTP, exibe e grava sem recodificar (teclas g/s/q)");
    g_option_context_add_main_entries(ctx, opcoes, NULL);
    GError *erro = NULL;
    if (!g_option_context_parse(ctx, &argc, &argv, &erro)) {
        g_printerr("ERRO nas opcoes: %s\n", erro->message);
        g_error_free(erro);
        goto cleanup;
    }
    if (endereco == NULL)
        endereco = g_strdup("0.0.0.0");
    if (app.formato == NULL)
        app.formato = g_strdup("mkv");
    if (app.prefixo == NULL)
        app.prefixo = g_strdup("recebido");

    gchar *teste_ext = g_strdup_printf("x.%s", app.formato);
    gboolean formato_ok = muxer_por_extensao(teste_ext) != NULL;
    g_free(teste_ext);
    if (porta < 1 || porta > 65535 || latencia < 0 || duracao < 0 || !formato_ok) {
        g_printerr("ERRO: opcoes invalidas. Use --help.\n");
        goto cleanup;
    }

    app.pipeline = gst_pipeline_new("receptor-tee");
    GstElement *udp   = criar("udpsrc", "udp");
    GstElement *jb    = criar("rtpjitterbuffer", "jitterbuffer");
    GstElement *depay = criar("rtph264depay", "rtp");
    GstElement *parse = criar("h264parse", "parser");
    GstElement *tee   = criar("tee", "tee");
    GstElement *fila  = criar("queue", "exibir-fila");
    GstElement *dec   = criar("avdec_h264", "exibir-decodificador");
    GstElement *conv  = criar("videoconvert", "exibir-conversor");
    GstElement *saida = sem_janela ? criar("fakesink", "exibir") : criar("autovideosink", "exibir");
    if (!app.pipeline || !udp || !jb || !depay || !parse || !tee || !fila || !dec || !conv ||
        !saida)
        goto cleanup;
    app.tee = tee;

    GstCaps *caps = gst_caps_from_string(
        "application/x-rtp, media=video, clock-rate=90000, encoding-name=H264, payload=96");
    g_object_set(udp, "address", endereco, "port", porta, "caps", caps,
                 "timeout", (guint64)(3 * GST_SECOND), NULL);
    gst_caps_unref(caps);
    g_object_set(jb, "latency", (guint)latencia, NULL);
    /* SPS/PPS antes de cada IDR: um arquivo novo pode comecar em qualquer keyframe */
    g_object_set(parse, "config-interval", -1, NULL);
    g_object_set(tee, "allow-not-linked", TRUE, NULL);
    if (sem_janela)
        g_object_set(saida, "sync", TRUE, NULL);

    gst_bin_add_many(GST_BIN(app.pipeline), udp, jb, depay, parse, tee, fila, dec, conv, saida,
                     NULL);
    if (!gst_element_link_many(udp, jb, depay, parse, tee, NULL) ||
        !gst_element_link_many(tee, fila, dec, conv, saida, NULL)) {
        g_printerr("ERRO: nao foi possivel ligar os elementos.\n");
        goto cleanup;
    }
    GstPad *pad = gst_element_get_static_pad(dec, "src");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, sonda_quadros, &app.quadros, NULL);
    gst_object_unref(pad);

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
        g_printerr("ERRO: a pipeline nao iniciou (porta em uso? arquivo gravavel?).\n");
        while (g_main_context_iteration(NULL, FALSE))
            ;
        goto cleanup;
    }

    g_print("Recebendo RTP H.264 em %s:%d (latencia %d ms): exibe %s",
            endereco, porta, latencia, sem_janela ? "(fakesink)" : "(janela)");
    if (gravar != NULL)
        g_print(" + grava em %s", gravar);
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
    g_print("Quadros exibidos (decodificados): %d\n", g_atomic_int_get(&app.quadros));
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
    g_free(endereco);
    g_free(gravar);
    g_free(app.formato);
    g_free(app.prefixo);
    return status;
}
