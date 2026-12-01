/*
 * Automacao residencial - PIC18F4550 @ 20 MHz (XC8 1.x ou 2.x)
 *
 * Mapa de pinos (confira se nao conflita com o nxlcd.h):
 *   RA0  (AN0)  : sensor LM35
 *   RA3  (VREF+): referencia externa de 1,5 V (VREF- = Vss = 0 V)
 *   RB0/1/2     : botoes (ativos em nivel baixo)
 *   RD0         : luz Sala    (liga/desliga)
 *   RD1         : luz Quarto  (liga/desliga)
 *   RC1  (CCP2) : luz Cozinha (PWM - dimmer)
 *   RC2  (CCP1) : ventoinha   (PWM, via transistor/MOSFET)
 *
 * Botoes: RB0 = proximo / diminui | RB1 = anterior / aumenta | RB2 = confirma / sai
 */

#include <xc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nxlcd.h"

#pragma config CPUDIV = OSC1_PLL2
#pragma config FOSC = HS
#pragma config WDT = OFF
#pragma config PBADEN = OFF
#pragma config LVP = OFF
#pragma config DEBUG = OFF
#pragma config MCLRE = ON
#pragma config CCP2MX = ON      // CCP2 em RC1

#ifndef _XTAL_FREQ
#define _XTAL_FREQ 20000000
#endif

// ---------- Definicoes ----------
#define BTN_RB0  0x01
#define BTN_RB1  0x02
#define BTN_RB2  0x04

#define VREF_SUP   1.5   // VREF+ em RA3
#define VREF_INF   0.0   // VREF- = Vss

#define LUZ_SALA    LATDbits.LATD0
#define LUZ_QUARTO  LATDbits.LATD1

#define N_LUZES      3
#define LUZ_PWM      2          // indice da luz com dimmer (Cozinha)

// Unidade do timer de desligamento da luz:
// 3600 = horas ("h") | 60 = minutos ("min") | 1 = segundos ("s", bom p/ teste)
#define SEG_POR_UNIDADE  60UL
#define NOME_UNIDADE     "min"
#define CONT_MAX         99

#define HISTERESE_X10    20     // histerese da ventoinha: 2,0 C
#define DEBOUNCE_MS      20
#define MSG_MS           1500   // tempo de exibicao das mensagens

// Enderecos na EEPROM
#define EE_MAGIC    0
#define EE_LIMITE   1
#define EE_FANMODO  2
#define EE_FANMAN   3
#define EE_BRILHO   4
#define EE_LUZ      5           // 3 bytes
#define EE_AGENDA   8           // 15 bytes
#define EE_ASSINA   0xA5

typedef struct {
    uint8_t on_h, on_m, off_h, off_m, ativa;
} agenda_t;

// ---------- Variaveis globais ----------
// Compartilhadas com a ISR
volatile uint32_t restante[N_LUZES];   // segundos restantes do timer de cada luz
volatile uint8_t  fim_mask = 0;        // bit i = timer da luz i terminou
volatile uint8_t  flag_leitura = 0;    // 1 s: hora de ler a temperatura
volatile uint8_t  novo_minuto = 0;     // virou o minuto: checar agenda
volatile uint8_t  hora = 0, minuto = 0, segundo = 0;

// Apenas main
uint8_t  luz_on[N_LUZES];
uint8_t  brilho = 100;                 // % da luz PWM
agenda_t agenda[N_LUZES];
uint8_t  aviso_mask = 0;

uint16_t temp_x10 = 0;                 // temperatura em decimos de grau
uint8_t  limite_temp = 30;             // C
uint8_t  fan_modo = 0;                 // 0 = automatico, 1 = manual
uint8_t  fan_manual = 50;              // % no modo manual
uint8_t  fan_ligada = 0;
uint8_t  fan_pct = 0;                  // % atual aplicado

char lcd_buf[17];
char lcd_cache[2][17];

static const char * const nome_luz[N_LUZES] = {"Sala", "Quarto", "Cozinha"};
static const char * const m_luz[]  = {"Sala", "Quarto", "Cozinha", "Voltar"};
static const char * const m_principal[] =
    {"Iluminacao", "Temperatura", "Ventilacao", "Resumo", "Configuracao"};
static const char * const m_cfg[] =
    {"Relogio", "Limite temp.", "Timer luz", "Agenda luz", "Voltar"};

// ---------- Prototipos ----------
void tarefas(void);
void aplica_luzes(void);
void salvar_config(void);

// ---------- Interrupcao: 1 segundo (Timer0) ----------
// XC8 1.x usa "interrupt"; XC8 2.x usa "__interrupt()"
#if defined(__XC8_VERSION) && (__XC8_VERSION < 2000)
void interrupt ISR(void)
#else
void __interrupt() ISR(void)
#endif
{
    uint8_t i;

    if(INTCONbits.TMR0IF == 1)
    {
        TMR0H = 0x67;
        TMR0L = 0x69;
        INTCONbits.TMR0IF = 0;

        flag_leitura = 1;

        // Relogio
        if(++segundo >= 60)
        {
            segundo = 0;
            if(++minuto >= 60)
            {
                minuto = 0;
                if(++hora >= 24)
                    hora = 0;
            }
            novo_minuto = 1;
        }

        // Timers de desligamento das luzes
        for(i = 0; i < N_LUZES; i++)
        {
            if(restante[i] > 0)
            {
                restante[i]--;
                if(restante[i] == 0)
                    fim_mask |= (uint8_t)(1 << i);
            }
        }
    }
}

// ---------- EEPROM (acesso direto aos registradores) ----------
uint8_t ee_ler(uint8_t end)
{
    EEADR = end;
    EECON1bits.EEPGD = 0;
    EECON1bits.CFGS = 0;
    EECON1bits.RD = 1;
    return EEDATA;
}

void ee_gravar(uint8_t end, uint8_t val)
{
    uint8_t gie;

    if(ee_ler(end) == val)      // evita desgaste desnecessario
        return;

    EEADR = end;
    EEDATA = val;
    EECON1bits.EEPGD = 0;
    EECON1bits.CFGS = 0;
    EECON1bits.WREN = 1;

    gie = INTCONbits.GIE;
    INTCONbits.GIE = 0;
    EECON2 = 0x55;
    EECON2 = 0xAA;
    EECON1bits.WR = 1;
    INTCONbits.GIE = gie;

    while(EECON1bits.WR);
    EECON1bits.WREN = 0;
    PIR2bits.EEIF = 0;
}

void salvar_config(void)
{
    uint8_t i;
    uint8_t *p = (uint8_t *)agenda;

    ee_gravar(EE_LIMITE, limite_temp);
    ee_gravar(EE_FANMODO, fan_modo);
    ee_gravar(EE_FANMAN, fan_manual);
    ee_gravar(EE_BRILHO, brilho);
    for(i = 0; i < N_LUZES; i++)
        ee_gravar(EE_LUZ + i, luz_on[i]);
    for(i = 0; i < sizeof(agenda); i++)
        ee_gravar(EE_AGENDA + i, p[i]);
    ee_gravar(EE_MAGIC, EE_ASSINA);
}

void carrega_config(void)
{
    uint8_t i;
    uint8_t *p = (uint8_t *)agenda;

    if(ee_ler(EE_MAGIC) != EE_ASSINA)
    {
        // Primeira execucao: grava os valores padrao
        memset(agenda, 0, sizeof(agenda));
        for(i = 0; i < N_LUZES; i++)
            luz_on[i] = 0;
        salvar_config();
        return;
    }

    limite_temp = ee_ler(EE_LIMITE);
    fan_modo    = ee_ler(EE_FANMODO) & 1;
    fan_manual  = ee_ler(EE_FANMAN);
    brilho      = ee_ler(EE_BRILHO);
    for(i = 0; i < N_LUZES; i++)
        luz_on[i] = ee_ler(EE_LUZ + i) & 1;
    for(i = 0; i < sizeof(agenda); i++)
        p[i] = ee_ler(EE_AGENDA + i);

    // Validacao (EEPROM corrompida)
    if(limite_temp < 20 || limite_temp > 60) limite_temp = 30;
    if(fan_manual > 100) fan_manual = 50;
    if(brilho < 10 || brilho > 100) brilho = 100;
    for(i = 0; i < N_LUZES; i++)
    {
        if(agenda[i].on_h > 23 || agenda[i].on_m > 59 ||
           agenda[i].off_h > 23 || agenda[i].off_m > 59 ||
           agenda[i].ativa > 1)
            memset(&agenda[i], 0, sizeof(agenda_t));
    }
}

// ---------- PWM (Timer2, ~5 kHz, resolucao 10 bits) ----------
void pwm_init(void)
{
    PR2 = 249;                  // periodo = 250 * 4 * 50 ns * 4 = 200 us
    T2CON = 0b00000101;         // prescaler 1:4, Timer2 ligado
    CCP1CON = 0x00;             // PWM desligado ate haver duty > 0
    CCP2CON = 0x00;
    LATCbits.LATC2 = 0;
    LATCbits.LATC1 = 0;
}

void set_pwm1(uint8_t pct)      // ventoinha (RC2)
{
    uint16_t d;
    if(pct == 0)                // duty 0: desliga o CCP e forca o pino em 0
    {
        CCP1CON = 0x00;
        LATCbits.LATC2 = 0;
        return;
    }
    if(pct > 100) pct = 100;
    d = (uint16_t)pct * 10;     // 0..1000
    CCPR1L = (uint8_t)(d >> 2);
    CCP1CON = 0x0C | (uint8_t)((d & 3) << 4);
}

void set_pwm2(uint8_t pct)      // luz da cozinha (RC1)
{
    uint16_t d;
    if(pct == 0)
    {
        CCP2CON = 0x00;
        LATCbits.LATC1 = 0;
        return;
    }
    if(pct > 100) pct = 100;
    d = (uint16_t)pct * 10;
    CCPR2L = (uint8_t)(d >> 2);
    CCP2CON = 0x0C | (uint8_t)((d & 3) << 4);
}

void aplica_luzes(void)
{
    LUZ_SALA   = luz_on[0];
    LUZ_QUARTO = luz_on[1];
    set_pwm2(luz_on[LUZ_PWM] ? brilho : 0);
}

// ---------- ADC + LM35 ----------
void adc_init(void)
{
    TRISAbits.TRISA0 = 1;       // AN0  (LM35)
    TRISAbits.TRISA3 = 1;       // AN3/VREF+ (1,5 V externo)

    // ADCON1: bit5 VCFG1 = 0 -> VREF- = Vss (0 V)
    //         bit4 VCFG0 = 1 -> VREF+ = pino RA3 (1,5 V)
    //         PCFG = 1011    -> AN0..AN3 analogicos, demais pinos digitais
    ADCON1 = 0x1B;              // 0b00011011
    ADCON2 = 0x95;              // justificado a direita, 4 TAD, Fosc/16
    ADCON0 = 0x01;              // canal AN0, ADC ligado
}

void ler_temperatura(void)
{
 uint8_t i;
    uint32_t soma = 0;
    float resolucao, valor_bit, tensao, temperatura;

    for(i = 0; i < 8; i++) // media de 8 amostras
    {
        ADCON0bits.GO_nDONE = 1;
        while(ADCON0bits.GO_nDONE);
        soma += ((uint16_t)ADRESH << 8) | ADRESL;
    }
    // Vref = 1,5 V (LM35: 10 mV/C, fundo de escala 150 C)
    valor_bit = (float)soma / 8.0;
    resolucao = 1.5 / 1023.0;
    tensao = resolucao * valor_bit;
    temperatura = tensao / 0.01;
    temp_x10 = (uint16_t)(temperatura * 10.0 + 0.5);
}


// ---------- Ventoinha ----------
void controla_ventoinha(void)
{
    uint16_t lim = (uint16_t)limite_temp * 10;
    uint16_t pct;

    if(fan_modo == 0)           // automatico
    {
        if(temp_x10 >= lim)
            fan_ligada = 1;
        else if(temp_x10 + HISTERESE_X10 <= lim)
            fan_ligada = 0;

        if(fan_ligada)
        {
            // 50% no limite, +1% a cada 0,1 C acima, ate 100%
            pct = 50 + ((temp_x10 > lim) ? (temp_x10 - lim) : 0);
            if(pct > 100) pct = 100;
            fan_pct = (uint8_t)pct;
        }
        else
            fan_pct = 0;
    }
    else                        // manual
    {
        fan_pct = fan_manual;
        fan_ligada = (fan_pct > 0);
    }
    set_pwm1(fan_pct);
}

// ---------- Relogio / agenda ----------
void le_relogio(uint8_t *h, uint8_t *m, uint8_t *s)
{
    di();
    *h = hora; *m = minuto; *s = segundo;
    ei();
}

void checa_agenda(void)
{
    uint8_t h, m, s, i;
    uint16_t agora, t_on, t_off;

    le_relogio(&h, &m, &s);
    agora = (uint16_t)h * 60 + m;

    for(i = 0; i < N_LUZES; i++)
    {
        if(!agenda[i].ativa)
            continue;

        t_on  = (uint16_t)agenda[i].on_h * 60 + agenda[i].on_m;
        t_off = (uint16_t)agenda[i].off_h * 60 + agenda[i].off_m;

        if(agora == t_on)
            luz_on[i] = 1;
        else if(agora == t_off)
        {
            luz_on[i] = 0;
            di(); restante[i] = 0; ei();
        }
    }
    aplica_luzes();
    salvar_config();
}

// ---------- Tarefas de fundo (chamadas em todos os loops) ----------
void tarefas(void)
{
    uint8_t i, m;

    if(flag_leitura)
    {
        flag_leitura = 0;
        ler_temperatura();
        controla_ventoinha();
    }

    if(fim_mask)
    {
        di(); m = fim_mask; fim_mask = 0; ei();
        for(i = 0; i < N_LUZES; i++)
        {
            if(m & (1 << i))
            {
                luz_on[i] = 0;
                aviso_mask |= (uint8_t)(1 << i);
            }
        }
        aplica_luzes();
        salvar_config();
    }

    if(novo_minuto)
    {
        novo_minuto = 0;
        checa_agenda();
    }
}

// ---------- LCD / botoes ----------

// Escreve na linha (0 ou 1) completando com espacos; so atualiza se mudou (sem cintilar)
void lcd_linha(uint8_t linha, const char *txt)
{
    uint8_t i = 0;

    while(i < 16 && txt[i] != '\0')
    {
        lcd_buf[i] = txt[i];
        i++;
    }
    while(i < 16)
    {
        lcd_buf[i] = ' ';
        i++;
    }
    lcd_buf[16] = '\0';

    if(strcmp(lcd_buf, lcd_cache[linha]) == 0)
        return;
    strcpy(lcd_cache[linha], lcd_buf);

    WriteCmdXLCD(linha == 0 ? 0x80 : 0xC0);
    putsXLCD(lcd_buf);
}

// Retorna 1 uma unica vez por clique (debounce + espera soltar)
uint8_t pressionado(uint8_t mascara)
{
    if((PORTB & mascara) == 0)
    {
        __delay_ms(DEBOUNCE_MS);
        if((PORTB & mascara) == 0)
        {
            while((PORTB & mascara) == 0)
                tarefas();      // nao para o sistema enquanto o botao esta apertado
            __delay_ms(DEBOUNCE_MS);
            return 1;
        }
    }
    return 0;
}

// Mostra avisos de fim de timer. Retorna 1 se mostrou algo.
uint8_t mostra_avisos(void)
{
    uint8_t i;
    char b[24];

    if(!aviso_mask)
        return 0;

    for(i = 0; i < N_LUZES; i++)
    {
        if(aviso_mask & (1 << i))
        {
            lcd_linha(0, "Timer encerrado");
            sprintf(b, "Apagou: %s", nome_luz[i]);
            lcd_linha(1, b);
            __delay_ms(MSG_MS);
        }
    }
    aviso_mask = 0;
    return 1;
}

void mensagem(const char *l0, const char *l1)
{
    lcd_linha(0, l0);
    lcd_linha(1, l1);
    __delay_ms(MSG_MS);
}

// Menu generico de 2 linhas com cursor ">"
uint8_t menu_generico(const char * const *itens, uint8_t n, uint8_t cursor, uint8_t principal)
{
    uint8_t ultimo = 255, base;
    char b0[24], b1[24];

    while(1)
    {
        tarefas();
        if(principal && mostra_avisos())
            ultimo = 255;

        if(cursor != ultimo)
        {
            base = cursor & 0xFE;
            sprintf(b0, "%c %s", (cursor == base) ? '>' : ' ', itens[base]);
            if(base + 1 < n)
                sprintf(b1, "%c %s", (cursor == base + 1) ? '>' : ' ', itens[base + 1]);
            else
                b1[0] = '\0';
            lcd_linha(0, b0);
            lcd_linha(1, b1);
            ultimo = cursor;
        }

        if(pressionado(BTN_RB0))
            cursor = (cursor + 1 >= n) ? 0 : cursor + 1;

        if(pressionado(BTN_RB1))
            cursor = (cursor == 0) ? n - 1 : cursor - 1;

        if(pressionado(BTN_RB2))
            return cursor;
    }
}

// Ajusta um valor numerico (RB0 diminui, RB1 aumenta, RB2 confirma), com wrap
uint8_t ajusta_valor(const char *titulo, uint8_t v, uint8_t vmin, uint8_t vmax)
{
    char b[24];

    lcd_linha(0, titulo);
    while(1)
    {
        tarefas();
        sprintf(b, "%u", v);
        lcd_linha(1, b);

        if(pressionado(BTN_RB0))
            v = (v <= vmin) ? vmax : v - 1;

        if(pressionado(BTN_RB1))
            v = (v >= vmax) ? vmin : v + 1;

        if(pressionado(BTN_RB2))
            return v;
    }
}

// Escolhe o ambiente. Retorna 0..N_LUZES-1, ou 255 para voltar.
uint8_t escolhe_luz(void)
{
    uint8_t s = menu_generico(m_luz, N_LUZES + 1, 0, 0);
    return (s == N_LUZES) ? 255 : s;
}

// ---------- Telas ----------

void tela_luz(uint8_t i)
{
    char b[24];
    uint32_t r;

    while(1)
    {
        tarefas();

        if(i == LUZ_PWM && luz_on[i])
            sprintf(b, "%s: %u%%", nome_luz[i], brilho);
        else
            sprintf(b, "%s: %s", nome_luz[i], luz_on[i] ? "ligada" : "apagada");
        lcd_linha(0, b);

        di(); r = restante[i]; ei();
        if(r > 0)
            sprintf(b, "Desl.em %lu:%02lu:%02lu",
                    (unsigned long)(r / 3600),
                    (unsigned long)((r / 60) % 60),
                    (unsigned long)(r % 60));
        else if(i == LUZ_PWM)
            sprintf(b, "0:L/D 1:Br 2:Sai");
        else
            sprintf(b, "0:Liga/Des 2:Sai");
        lcd_linha(1, b);

        if(pressionado(BTN_RB0))
        {
            luz_on[i] ^= 1;
            if(!luz_on[i])
            {
                di(); restante[i] = 0; ei();
            }
            aplica_luzes();
            salvar_config();
        }

        if(i == LUZ_PWM && pressionado(BTN_RB1))
        {
            brilho = (brilho >= 100) ? 10 : brilho + 10;
            luz_on[i] = 1;
            aplica_luzes();
            salvar_config();
        }

        if(pressionado(BTN_RB2))
            return;
    }
}

void tela_iluminacao(void)
{
    uint8_t i;
    while((i = escolhe_luz()) != 255)
        tela_luz(i);
}

void tela_temperatura(void)
{
    char b[24];

    lcd_linha(0, "Temp. da casa");
    while(!pressionado(BTN_RB2))
    {
        tarefas();
        sprintf(b, "%u.%u C  Lim:%u", temp_x10 / 10, temp_x10 % 10, limite_temp);
        lcd_linha(1, b);
    }
}

void tela_ventilacao(void)
{
    // Posicao unica: 0 = Auto, 1 = manual 0%, 2 = manual 10%, ... 11 = manual 100%
    char b[24];
    uint8_t pos, nova;

    pos = fan_modo ? (uint8_t)(1 + (fan_manual + 5) / 10) : 0;
    if(pos > 11) pos = 11;

    while(1)
    {
        tarefas();
        sprintf(b, "%s %u%% %u.%uC", fan_modo ? "Man" : "Auto",
                fan_pct, temp_x10 / 10, temp_x10 % 10);
        lcd_linha(0, b);
        lcd_linha(1, "0:- 1:+  2:Sai");

        nova = pos;
        if(pressionado(BTN_RB0) && nova > 0)  nova--;     // diminui (ate Auto)
        if(pressionado(BTN_RB1) && nova < 11) nova++;     // aumenta (ate 100%)

        if(nova != pos)
        {
            pos = nova;
            if(pos == 0)
                fan_modo = 0;
            else
            {
                fan_modo = 1;
                fan_manual = (uint8_t)((pos - 1) * 10);
            }
            controla_ventoinha();
            salvar_config();
        }

        if(pressionado(BTN_RB2))
            return;
    }
}

void tela_resumo(void)
{
    char b[24];
    uint8_t h, m, s;

    while(!pressionado(BTN_RB2))
    {
        tarefas();
        le_relogio(&h, &m, &s);
        sprintf(b, "%02u:%02u:%02u %u.%uC", h, m, s, temp_x10 / 10, temp_x10 % 10);
        lcd_linha(0, b);
        sprintf(b, "S%u Q%u C%u V%u%%", luz_on[0], luz_on[1], luz_on[2], fan_pct);
        lcd_linha(1, b);
    }
}

void tela_relogio(void)
{
    uint8_t h, m, s;

    le_relogio(&h, &m, &s);
    h = ajusta_valor("Acertar hora", h, 0, 23);
    m = ajusta_valor("Acertar minuto", m, 0, 59);

    di();
    hora = h; minuto = m; segundo = 0;
    ei();
    novo_minuto = 1;

    mensagem("Relogio ajustado", "");
}

void tela_timer(void)
{
    uint8_t i, cont;

    i = escolhe_luz();
    if(i == 255)
        return;

    cont = ajusta_valor("Desliga em (" NOME_UNIDADE ")", 0, 0, CONT_MAX);

    di();
    restante[i] = (uint32_t)cont * SEG_POR_UNIDADE;
    ei();

    if(cont > 0)
    {
        luz_on[i] = 1;          // iniciar o timer acende a luz
        aplica_luzes();
        salvar_config();
        mensagem("Timer ligado", nome_luz[i]);
    }
    else
        mensagem("Timer cancelado", nome_luz[i]);
}

void tela_agenda(void)
{
    uint8_t i;
    agenda_t *a;

    i = escolhe_luz();
    if(i == 255)
        return;
    a = &agenda[i];

    a->ativa = ajusta_valor("Ativa? 0=N 1=S", a->ativa, 0, 1);
    if(a->ativa)
    {
        a->on_h  = ajusta_valor("Liga: hora",      a->on_h,  0, 23);
        a->on_m  = ajusta_valor("Liga: minuto",    a->on_m,  0, 59);
        a->off_h = ajusta_valor("Desliga: hora",   a->off_h, 0, 23);
        a->off_m = ajusta_valor("Desliga: minuto", a->off_m, 0, 59);
    }
    salvar_config();
    mensagem(a->ativa ? "Agenda salva" : "Agenda desativada", nome_luz[i]);
}

void tela_config(void)
{
    uint8_t s = 0;

    while(1)
    {
        s = menu_generico(m_cfg, 5, s, 0);
        switch(s)
        {
            case 0: tela_relogio(); break;
            case 1:
                limite_temp = ajusta_valor("Limite temp. (C)", limite_temp, 20, 60);
                controla_ventoinha();
                salvar_config();
                break;
            case 2: tela_timer();   break;
            case 3: tela_agenda();  break;
            case 4: return;
        }
    }
}

// ---------- Programa principal ----------
void main(void)
{
    uint8_t sel = 0;
    uint8_t i;

    TRISE = 0x00;
    TRISD = 0x00;
    TRISC = 0x00;               // RC1 (CCP2) e RC2 (CCP1) como saida
    TRISBbits.RB0 = 1;
    TRISBbits.RB1 = 1;
    TRISBbits.RB2 = 1;

    INTCON2bits.RBPU = 0;       // pull-ups internos do PORTB

    for(i = 0; i < N_LUZES; i++)
        restante[i] = 0;
    LUZ_SALA = 0;
    LUZ_QUARTO = 0;

    adc_init();
    pwm_init();

    // Timer0: 16 bits, Fosc/4, prescaler 1:128 -> estouro a cada ~1 s
    T0CONbits.T08BIT = 0;
    T0CONbits.T0CS = 0;
    T0CONbits.PSA = 0;
    T0CONbits.T0PS = 0b110;
    TMR0H = 0x67;
    TMR0L = 0x69;

    INTCONbits.TMR0IF = 0;
    INTCONbits.TMR0IE = 1;
    INTCONbits.PEIE = 1;
    INTCONbits.GIE = 1;

    T0CONbits.TMR0ON = 1;

    carrega_config();
    aplica_luzes();
    ler_temperatura();
    controla_ventoinha();

    OpenXLCD(FOUR_BIT & LINES_5X7);
    WriteCmdXLCD(0x01);
    __delay_ms(2);
    WriteCmdXLCD(0x0C);

    mensagem(" Menu da casa", "   Bem vindo");

    while(1)
    {
        sel = menu_generico(m_principal, 5, sel, 1);

        switch(sel)
        {
            case 0: tela_iluminacao();  break;
            case 1: tela_temperatura(); break;
            case 2: tela_ventilacao();  break;
            case 3: tela_resumo();      break;
            case 4: tela_config();      break;
        }
    }
}
