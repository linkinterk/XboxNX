/* XboxNX — la red del Xbox: un "XNet" de juguete maneja la tarjeta como el
 * driver del XDK; del otro lado, otra consola y un "Internet" en esta PC. */
#define NET_PRUEBA 1
#include "../source/net.c"

static Kernel *K;
static Vm VM;
static bool g_id;
bool kernel_net_identity(Kernel *k, bool live, uint8_t mac[6])
{
    (void)k;
    static const uint8_t m[6] = {0x00, 0x50, 0xF2, 0x11, 0x22, 0x33};
    memcpy(mac, m, 6);
    return live && g_id;
}
const char *kernel_live_info(void) { return "prueba"; }
const char *kernel_live_hint(void) { return ""; }
#define CHECK(c, ...) do { if (!(c)) { printf("FALLA (línea %d): ", __LINE__); printf(__VA_ARGS__); puts(""); exit(1); } } while (0)
#define TXR 0x10000u
#define RXR 0x11000u
#define TXB 0x20000u
#define RXB 0x40000u
#define NRX 16
static unsigned txi, rxi;
static bool pend;
static void W(uint32_t o, uint32_t v) { net_write(K, o, 4, v); }
static void rx_arm(unsigned i)
{
    uint32_t b = RXB + i * 2048;
    uint16_t l = 1535, f = RX_AVAIL;
    memcpy(VM.ram + RXR + i * 8, &b, 4), memcpy(VM.ram + RXR + i * 8 + 4, &l, 2), memcpy(VM.ram + RXR + i * 8 + 6, &f, 2);
}
static void driver_start(void)
{
    txi = rxi = pend = 0;
    memset(VM.ram + TXR, 0, 0x2000);
    for (unsigned i = 0; i < NRX; i++) rx_arm(i);
    W(R_TXRX_CONTROL, TXRX_RESET | 4), W(R_TXRX_CONTROL, 0);
    W(R_MAC_A, 0x11F25000u), W(R_MAC_B, 0x3322u);
    W(R_PACKET_FILTER, 0x7F0020), W(R_RING_SIZE, (NRX - 1) << 16 | 7);
    W(R_TX_RING, TXR), W(R_RX_RING, RXR);
    W(R_IRQ_MASK, 0x13), W(R_TX_CONTROL, 1), W(R_RX_CONTROL, 1);
}
static void tx(const uint8_t *f, int n) /* en dos trozos, como XNet */
{
    int a = n > 40 ? 40 : n;
    for (int p = 0; p < (n > a ? 2 : 1); p++) {
        uint32_t b = TXB + txi * 2048;
        int l = p ? n - a : a;
        memcpy(VM.ram + b, f + (p ? a : 0), (size_t)l);
        uint16_t len = (uint16_t)(l - 1), fl = (uint16_t)(TX_VALID | ((p || n == a) ? 1 : 0));
        memcpy(VM.ram + TXR + txi * 8, &b, 4), memcpy(VM.ram + TXR + txi * 8 + 4, &len, 2), memcpy(VM.ram + TXR + txi * 8 + 6, &fl, 2);
        txi = (txi + 1) & 7;
    }
    W(R_TXRX_CONTROL, TXRX_KICK);
    CHECK(REG(R_IRQ_STATUS) & IRQ_TX, "sin aviso de enviado");
    W(R_IRQ_STATUS, IRQ_TX);
}
static int rx(uint8_t *o, int ms)
{
    for (int t = 0; t <= ms; t++) {
        net_tick(K);
        uint16_t f, l;
        memcpy(&f, VM.ram + RXR + rxi * 8 + 6, 2), memcpy(&l, VM.ram + RXR + rxi * 8 + 4, 2);
        if (!(f & RX_AVAIL)) {
            CHECK(net_irq() || pend, "recibido sin interrupción");
            pend = REG(R_RX_NEXT) != RXR + ((rxi + 1) % NRX) * 8; /* el mismo aviso trajo más */
            CHECK(f == RX_DONE, "descriptor %x", f);
            memcpy(o, VM.ram + RXB + rxi * 2048, l);
            rx_arm(rxi);
            rxi = (rxi + 1) % NRX;
            W(R_IRQ_STATUS, IRQ_RX);
            return l;
        }
        usleep(1000);
    }
    return 0;
}
static int ipf(uint8_t *f, uint32_t dst, uint8_t proto, const uint8_t *p, int n)
{
    static const uint8_t me[6] = {0x00, 0x50, 0xF2, 0x11, 0x22, 0x33};
    memcpy(f, g_rmac, 6), memcpy(f + 6, me, 6), put16(f + 12, 0x800);
    memset(f + 14, 0, 20);
    f[14] = 0x45, put16(f + 16, 20 + (uint32_t)n), f[22] = 64, f[23] = proto;
    put32(f + 26, 0x0A112233u + 2), put32(f + 30, dst), put16(f + 24, csum(f + 14, 20, 0));
    memcpy(f + 34, p, (size_t)n);
    return 34 + n;
}
static int tcpf(uint8_t *f, uint32_t dst, uint16_t port, uint32_t seq, uint32_t ack, uint8_t fl, const char *d)
{
    uint8_t g[1500];
    size_t n = strlen(d);
    memset(g, 0, 20);
    put16(g, 1055), put16(g + 2, port), put32(g + 4, seq), put32(g + 8, ack), g[12] = 0x50, g[13] = fl, put16(g + 14, 8192);
    memcpy(g + 20, d, n);
    return ipf(f, dst, 6, g, 20 + (int)n);
}
static void *echo(void *a)
{
    int s = *(int *)a;
    uint8_t b[4000];
    for (;;) {
        struct sockaddr_in f;
        socklen_t l = sizeof(f);
        ssize_t n = recvfrom(s, b, sizeof(b), 0, (struct sockaddr *)&f, &l);
        if (n <= 0) return NULL;
        b[0] ^= 0xFF;
        sendto(s, b, (size_t)n, 0, (struct sockaddr *)&f, l);
    }
}
#define BIG 300000
static void *http(void *a)
{
    int s = accept(*(int *)a, NULL, NULL);
    char q[200];
    ssize_t n = recv(s, q, sizeof(q), 0);
    CHECK(n > 0 && !memcmp(q, "GET /x", 6), "el servidor no recibió el pedido");
    uint8_t *b = malloc(BIG);
    for (int i = 0; i < BIG; i++) b[i] = (uint8_t)(i * 7 + (i >> 8));
    for (int o = 0; o < BIG;) { ssize_t w = send(s, b + o, (size_t)(BIG - o), 0); CHECK(w > 0, "envío"); o += (int)w; }
    free(b);
    close(s);
    return NULL;
}
int main(void)
{
    uint8_t f[2000], g[2000];
    K = calloc(1, sizeof(*K));
    CHECK(vm_init(&VM), "sin RAM");
    K->vm = &VM;
    setenv("XBOXNX_NET_DEST", "127.0.0.1", 1); /* la "difusión" va a la otra consola */
    /* la otra consola: otro socket en un puerto propio no puede ser (es fijo): se turnan */
    net_set_log("/tmp/red_prueba.txt");
    net_attach(K);
    CHECK(!net_on(), "encendida sin pedirla");
    net_set_mode(NET_LINK);
    net_attach(K);
    CHECK(net_on(), "no arrancó");
    driver_start();
    W(R_MDIO_ADDR, 1 << 5 | 1);
    CHECK(net_read(R_MDIO_DATA, 4) & 4, "sin enlace en el PHY");
    CHECK(net_read(0x145, 1) == 0 && net_read(R_TXRX_CONTROL, 1) & 8, "lecturas de un byte");
    /* DHCP */
    memset(g, 0, sizeof(g));
    put16(g, 68), put16(g + 2, 67), put16(g + 4, 308);
    g[8] = 1, g[9] = 1, g[10] = 6, put32(g + 12, 0xCAFE1234u), put32(g + 8 + 236, 0x63825363u), g[8 + 240] = 53, g[8 + 241] = 1, g[8 + 242] = 1, g[8 + 243] = 255;
    int n = ipf(f, 0xFFFFFFFFu, 17, g, 308);
    memset(f, 255, 6);
    tx(f, n);
    n = rx(g, 200);
    CHECK(n > 300 && g[42 + 16] == 10 && get32(g + 42 + 4) == 0xCAFE1234u, "DHCP");
    /* System Link: lo que sale vuelve (somos nosotros mismos): se descarta */
    uint8_t bc[300];
    for (int i = 0; i < 300; i++) bc[i] = (uint8_t)i;
    memset(bc, 255, 6), memcpy(bc + 6, N.mac, 6), put16(bc + 12, 0x800);
    tx(bc, 300);
    CHECK(rx(g, 60) == 0, "oyó su propia trama");
    CHECK(N.links == 1, "no salió al enlace");
    /* otra consola manda */
    int o = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = addr_of(0x7F000001u, LINK_PORT);
    uint8_t d[304];
    memcpy(d, "XBL1", 4), memcpy(d + 4, bc, 300), d[4 + 11] = 0x99;
    for (int i = 0; i < 40; i++) { /* más que el anillo */
        d[100] = (uint8_t)i;
        sendto(o, d, 304, 0, (struct sockaddr *)&a, sizeof(a));
    }
    for (int i = 0; i < 40; i++) {
        n = rx(g, 200);
        CHECK(n == 300 && g[96] == i && !memcmp(g, d + 4, 90), "trama %d de la otra consola (%d bytes)", i, n);
    }
    memcpy(d + 4, "\x00\x50\xF2\x11\x22\x44", 6); /* para una tercera: no */
    sendto(o, d, 304, 0, (struct sockaddr *)&a, sizeof(a));
    CHECK(rx(g, 60) == 0, "tomó una trama ajena");
    /* sin identidad, nada a Internet */
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    a = addr_of(0x7F000001u, 0);
    CHECK(!bind(u, (struct sockaddr *)&a, sizeof(a)), "bind");
    socklen_t l = sizeof(a);
    getsockname(u, (struct sockaddr *)&a, &l);
    uint16_t up = ntohs(a.sin_port);
    pthread_t t1, t2;
    pthread_create(&t1, NULL, echo, &u);
    uint8_t p[3000];
    put16(p, 3074), put16(p + 2, up), put16(p + 4, 8 + 100), put16(p + 6, 0);
    for (int i = 0; i < 2900; i++) p[8 + i] = (uint8_t)(i * 3);
    for (int v = 0; v < 2; v++) { /* v=0: pide Insignia sin EEPROM */
        g_id = v;
        net_set_mode(NET_LIVE);
        net_attach(K);
        driver_start();
        n = ipf(f, 0x7F000001u, 17, p, 108);
        tx(f, n);
        n = rx(g, v ? 500 : 100);
        CHECK(v ? n == 142 && g[42] == 0xFF && get16(g + 34) == up && get16(g + 36) == 3074 : n == 0, v ? "UDP no volvió (%d)" : "salió a Internet sin identidad (%d)", n);
    }
    { /* v0.20.50: la consola se durmió: el socket ya no sirve; se abre otro y sale igual */
        int nulo = open("/dev/null", O_RDWR), roto = -1;
        for (int i = 0; i < MAX_UDP; i++) roto = g_udp[i].s >= 0 && g_udp[i].port == 3074 ? g_udp[i].s : roto;
        CHECK(roto >= 0 && nulo >= 0 && dup2(nulo, roto) == roto, "sin socket que romper");
        close(nulo);
        tx(f, ipf(f, 0x7F000001u, 17, p, 108));
        n = rx(g, 500);
        CHECK(n == 142 && g[42] == 0xFF && get16(g + 34) == up && get16(g + 36) == 3074, "UDP no volvió después de dormir (%d)", n);
    }
    /* ARP y ping al enrutador */
    memset(f, 255, 6), memcpy(f + 6, N.mac, 6), put16(f + 12, 0x806), put16(f + 14, 1), put16(f + 16, 0x800), f[18] = 6, f[19] = 4, put16(f + 20, 1);
    memcpy(f + 22, N.mac, 6), put32(f + 28, 0x0A112235u), memset(f + 32, 0, 6), put32(f + 38, ROUTER_IP);
    tx(f, 42);
    CHECK(rx(g, 200) == 42 && get16(g + 20) == 2 && !memcmp(g + 22, g_rmac, 6), "ARP");
    /* la dirección que trae una respuesta del DNS: con alias delante, sin nada y cortada */
    {
        static const uint8_t an[] = {1, 2, 0x81, 0x80, 0, 1, 0, 2, 0, 0, 0, 0, 2, 'a', 's', 1, 'x', 0, 0, 1, 0, 1,
                                     0xC0, 12, 0, 5, 0, 1, 0, 0, 1, 0, 0, 4, 1, 'y', 0xC0, 15,
                                     0xC0, 34, 0, 1, 0, 1, 0, 0, 1, 0, 0, 4, 9, 8, 7, 6};
        CHECK(dns_answer(an, sizeof(an)) == 0x09080706u, "respuesta %08X", dns_answer(an, sizeof(an)));
        for (int i = 0; i < (int)sizeof(an); i++) {
            uint8_t *c = malloc((size_t)i + 1);
            memcpy(c, an, (size_t)i);
            CHECK(dns_answer(c, i) == 0, "cortada en %d", i);
            free(c);
        }
    }
    /* si el DNS de Insignia dio otra dirección, esa es la que recibe el juego */
    usleep(60000); /* que la prueba del arranque termine */
    g_live_ip[1] = 0x09080706u;
    /* los nombres de Insignia, contestados aquí, como si fuera el DNS que se preguntó */
    {
        static const uint8_t qn[] = {0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 3, 'T', 'G', 'S', 8, 'x', 'b', 'o', 'x', 'l', 'i', 'v', 'e',
                                     3, 'c', 'o', 'm', 0, 0, 1, 0, 1};
        uint8_t u[100];
        put16(u, 1256), put16(u + 2, 53), put16(u + 4, 8 + sizeof(qn)), put16(u + 6, 0);
        memcpy(u + 8, qn, sizeof(qn));
        tx(f, ipf(f, 0x01010101u, 17, u, 8 + (int)sizeof(qn)));
        n = rx(g, 300);
        CHECK(n == 42 + (int)sizeof(qn) + 16 && get32(g + 26) == 0x01010101u && get16(g + 36) == 1256 && get16(g + 42) == 0x1234 &&
                  get32(g + n - 4) == 0x09080706u && !memcmp(g + 54, qn + 12, sizeof(qn) - 12), "DNS de respaldo (%d)", n);
        g_live_ip[1] = 0; /* no contestó: la dirección de la guía */
        tx(f, ipf(f, 0x01010101u, 17, u, 8 + (int)sizeof(qn)));
        n = rx(g, 300);
        CHECK(n > 0 && get32(g + n - 4) == DNS1, "DNS sin prueba (%d)", n);
        memcpy(u + 21, "ZZZ", 3), u[9] = 0x77; /* otro nombre: a quien toque; no se inventa */
        tx(f, ipf(f, 0x01010101u, 17, u, 8 + (int)sizeof(qn)));
        n = rx(g, 1200);
        CHECK(n == 0 || get32(g + n - 4) != DNS1, "inventó un nombre");
    }
    /* UDP partido en dos, ida y vuelta */
    put16(p + 4, 8 + 2900);
    n = ipf(f, 0x7F000001u, 17, p, 1480), put16(f + 18, 77), put16(f + 20, 0x2000);
    tx(f, n);
    n = ipf(f, 0x7F000001u, 17, p + 1480, 2908 - 1480), put16(f + 18, 77), put16(f + 20, 1480 / 8);
    tx(f, n);
    CHECK(rx(g, 500) == 1514 && g[42] == 0xFF, "primer trozo");
    CHECK(rx(g, 500) == 34 + 1428 && !memcmp(g + 34, p + 1480, 1428), "segundo trozo");
    /* TCP: un pedido y 300 KB de vuelta */
    int s = socket(AF_INET, SOCK_STREAM, 0);
    a = addr_of(0x7F000001u, 0);
    CHECK(!bind(s, (struct sockaddr *)&a, sizeof(a)) && !listen(s, 4), "listen");
    l = sizeof(a), getsockname(s, (struct sockaddr *)&a, &l);
    uint16_t tp = ntohs(a.sin_port);
    pthread_create(&t2, NULL, http, &s);
    uint32_t seq = 1000, ack = 0;
    tx(f, tcpf(f, 0x7F000001u, tp, seq++, 0, F_SYN, ""));
    n = rx(g, 1000);
    CHECK(n >= 54 && g[47] == (F_SYN | F_ACK) && get32(g + 42) == seq, "SYN-ACK");
    ack = get32(g + 38) + 1;
    tx(f, tcpf(f, 0x7F000001u, tp, seq, ack, F_ACK, ""));
    tx(f, tcpf(f, 0x7F000001u, tp, seq, ack, F_ACK | F_PSH, "GET /x HTTP/1.0\r\n\r\n"));
    seq += 19;
    int gotb = 0, lost = 0, fin = 0;
    for (int i = 0; i < 5000 && !fin; i++) {
        n = rx(g, 2000);
        CHECK(n, "TCP se quedó en %d bytes", gotb);
        uint32_t sq = get32(g + 38);
        int pl = get16(g + 16) - 40;
        if (++lost % 50 == 0) continue; /* una de cada 50 se pierde */
        if (sq == ack) {
            for (int j = 0; j < pl; j++, gotb++) CHECK(g[54 + j] == (uint8_t)(gotb * 7 + (gotb >> 8)), "byte %d", gotb);
            ack += (uint32_t)pl;
            if (g[47] & F_FIN) ack++, fin = 1;
        }
        tx(f, tcpf(f, 0x7F000001u, tp, seq, ack, F_ACK, ""));
    }
    CHECK(gotb == BIG && fin, "TCP: %d bytes, fin %d", gotb, fin);
    tx(f, tcpf(f, 0x7F000001u, tp, seq, ack, F_ACK | F_FIN, ""));
    n = rx(g, 500);
    CHECK(n && get32(g + 42) == seq + 1, "sin ACK del FIN");
    pthread_join(t2, NULL);
    char st[160];
    net_status(st, sizeof(st));
    printf("estado: %s\n", st);
    net_exit();
    CHECK(!net_on(), "siguió encendida");
    puts("todo bien (red)");
    return 0;
}
