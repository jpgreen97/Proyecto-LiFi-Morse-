#define F_CPU 16000000UL
#include <avr/io.h>
#include <avr/interrupt.h>
#include <util/delay.h>

// --- UMBRALES DE TIEMPO EN MILISEGUNDOS ---
#define RUIDO_MAX        20   // Filtro anti-focos
#define UMBRAL_PUNTO_MAX 200  // Punto = ~100ms
#define UMBRAL_RAYA_MIN  200  // Raya = ~300ms
#define ESPACIO_LETRA    250  // Silencio para cambiar de letra (300ms real)
#define ESPACIO_PALABRA  700  // Silencio ITU para espacio entre palabras (700ms real)
#define TIEMPO_LIMPIAR   4000 // Inactividad para borrar pantalla (4 segundos)

// Variables globales de banderas
volatile uint16_t tiempo_pulso = 0;
volatile uint8_t flag_pulso_completado = 0;
volatile uint8_t flag_espacio_letra = 0;
volatile uint8_t flag_espacio_palabra = 0;
volatile uint8_t flag_limpiar_pantalla = 0;

volatile uint8_t palabra_activa = 0; // Evita que imprima espacios infinitos
uint8_t nodo_actual = 1;

const char alfabeto_morse[64] = {
	'*', '*', 'E', 'T', 'I', 'A', 'N', 'M', 'S', 'U', 'R', 'W', 'D', 'K', 'G', 'O',
	'H', 'V', 'F', '*', 'L', '*', 'P', 'J', 'B', 'X', 'C', 'Y', 'Z', 'Q', '*', '*',
	'5', '4', '*', '3', '*', '*', '*', '2', '*', '*', '*', '*', '*', '*', '*', '1',
	'6', '*', '/', '*', '*', '*', '*', '*', '7', '*', '*', '*', '8', '*', '9', '0'
};

// ==========================================
// FUNCIONES I2C Y LCD
// ==========================================
#define LCD_ADDR 0x40

void I2C_Init() { TWSR = 0x00; TWBR = 72; TWCR = (1 << TWEN); }
void I2C_Start() { TWCR = (1 << TWINT) | (1 << TWSTA) | (1 << TWEN); while (!(TWCR & (1 << TWINT))); }
void I2C_Stop() { TWCR = (1 << TWINT) | (1 << TWSTO) | (1 << TWEN); }
void I2C_Write(uint8_t data) { TWDR = data; TWCR = (1 << TWINT) | (1 << TWEN); while (!(TWCR & (1 << TWINT))); }

void LCD_Send(uint8_t valor, uint8_t modo) {
	uint8_t alto = valor & 0xF0; uint8_t bajo = (valor << 4) & 0xF0;
	uint8_t rs_mask = (modo == 1) ? 0x01 : 0x00;
	I2C_Start(); I2C_Write(LCD_ADDR);
	I2C_Write(alto | rs_mask | 0x04); _delay_us(1); I2C_Write(alto | rs_mask | 0x00); _delay_us(50);
	I2C_Write(bajo | rs_mask | 0x04); _delay_us(1); I2C_Write(bajo | rs_mask | 0x00); _delay_us(50);
	I2C_Stop();
}
void LCD_Cmd(uint8_t cmd) { LCD_Send(cmd, 0); _delay_ms(2); }
void LCD_Char(char data) { LCD_Send(data, 1); }
void LCD_Init() { _delay_ms(50); LCD_Cmd(0x33); LCD_Cmd(0x32); LCD_Cmd(0x28); LCD_Cmd(0x0C); LCD_Cmd(0x01); _delay_ms(2); }

// ==========================================
// CONFIGURACIÓN DE PERIFÉRICOS
// ==========================================
void TIMER1_Init() {
	TCCR1B |= (1 << WGM12);
	TCCR1B |= (1 << CS11) | (1 << CS10);
	OCR1A = 249;             // 1 Milisegundo exacto
	TIMSK1 |= (1 << OCIE1A);
}

void BUZZER_Init() {
	DDRD |= (1 << DDD5);
	TCCR0A = (1 << WGM01) | (1 << WGM00);
	TCCR0B = (1 << CS01) | (1 << CS00);
	OCR0B = 0;
}

// ==========================================
// MÁQUINA DE ESTADOS (TIMER 1ms + DEBOUNCE)
// ==========================================
ISR(TIMER1_COMPA_vect) {
	static uint16_t contador_on = 0;
	static uint16_t contador_off = 0;
	static uint8_t estado_anterior = 0;
	static uint8_t integrador_ruido = 0;
	static uint8_t estado_estable = 0;

	// Lectura física del pin A0
	uint8_t lectura_pin = (PINC & (1 << PINC0)) ? 1 : 0;

	// Filtro integrador (Debounce anti-rebotes)
	if (lectura_pin == 1) {
		if (integrador_ruido < 15) integrador_ruido++;
		} else {
		if (integrador_ruido > 0) integrador_ruido--;
	}

	if (integrador_ruido >= 12) estado_estable = 1;
	else if (integrador_ruido <= 3) estado_estable = 0;

	// --- PROCESAMIENTO DE ESTADOS ---
	if (estado_estable == 1) {
		contador_on++;
		contador_off = 0;
		palabra_activa = 1; // Registramos que la transmisión comenzó
		
		TCCR0A |= (1 << COM0B1); OCR0B = 127;
		estado_anterior = 1;
	}
	else {
		OCR0B = 0; TCCR0A &= ~(1 << COM0B1); PORTD &= ~(1 << PORTD5);

		if (estado_anterior == 1) {
			tiempo_pulso = contador_on;
			flag_pulso_completado = 1;
			contador_on = 0;
		}
		
		contador_off++;
		
		// 1. Detectar fin de letra (250ms)
		if (contador_off == ESPACIO_LETRA && nodo_actual > 1) {
			flag_espacio_letra = 1;
		}
		// 2. Detectar fin de palabra (700ms)
		else if (contador_off == ESPACIO_PALABRA && palabra_activa == 1) {
			flag_espacio_palabra = 1;
			palabra_activa = 0; // Se apaga para no meter múltiples espacios seguidos
		}
		// 3. Detectar inactividad total para borrar pantalla (4000ms)
		else if (contador_off == TIEMPO_LIMPIAR) {
			flag_limpiar_pantalla = 1;
		}
		
		estado_anterior = 0;
	}
}

// ==========================================
// PROGRAMA PRINCIPAL
// ==========================================
int main(void) {
	I2C_Init();
	LCD_Init();
	BUZZER_Init();
	DDRC &= ~(1 << DDC0);
	TIMER1_Init();
	sei();
	
	// Interfaz inicial
	LCD_Cmd(0x80);
	LCD_Char('L'); LCD_Char('i'); LCD_Char('F'); LCD_Char('i'); LCD_Char(' ');
	LCD_Char('M'); LCD_Char('o'); LCD_Char('r'); LCD_Char('s'); LCD_Char('e');
	LCD_Cmd(0xC0);
	
	while (1) {
		// --- 1. PROCESAR PULSOS DE LUZ ---
		if (flag_pulso_completado) {
			flag_pulso_completado = 0;
			if (tiempo_pulso > RUIDO_MAX) {
				if (tiempo_pulso < UMBRAL_PUNTO_MAX) nodo_actual = (nodo_actual * 2);
				else nodo_actual = (nodo_actual * 2) + 1;
				
				if (nodo_actual >= 64) nodo_actual = 1;
			}
		}

		// --- 2. IMPRIMIR LETRA TERMINADA ---
		if (flag_espacio_letra) {
			flag_espacio_letra = 0;
			char letra_final = alfabeto_morse[nodo_actual];
			if (letra_final != '*') LCD_Char(letra_final);
			nodo_actual = 1;
		}

		// --- 3. IMPRIMIR ESPACIO ENTRE PALABRAS ---
		if (flag_espacio_palabra) {
			flag_espacio_palabra = 0;
			LCD_Char(' '); // Pinta un espacio en blanco
		}

		// --- 4. AUTO-LIMPIEZA DE PANTALLA ---
		if (flag_limpiar_pantalla) {
			flag_limpiar_pantalla = 0;
			nodo_actual = 1;
			
			LCD_Cmd(0x01); // Comando I2C para limpiar toda la pantalla
			_delay_ms(2);
			
			// Volver a pintar el título estático en la primera línea
			LCD_Cmd(0x80);
			LCD_Char('L'); LCD_Char('i'); LCD_Char('F'); LCD_Char('i'); LCD_Char(' ');
			LCD_Char('M'); LCD_Char('o'); LCD_Char('r'); LCD_Char('s'); LCD_Char('e');
			
			// Mover el cursor a la segunda línea para el próximo mensaje
			LCD_Cmd(0xC0);
		}
	}
}