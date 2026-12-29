#pragma once

/*
woort_opcode_super.h
*/

typedef enum woort_Opcode_SuperCode_t
{
    /* ___________________________________________________________________________________________________________
       |__Main_Command(6bits)___|__Mode_(2bits)__|__A_(8bits)__ _|__B_(8bits)____|__C_(8bits)____|__EX_(32bits)__| */
    /* ExampleA */              /*_______________|_______________|_______________|_______X_______|_______________|  */
    WOORT_OPCODE_SUPER_VECLEN,  /*_______________|___R_ONLY_S8___|___W_ONLY_S8___|_______X_______|_______X_______|  */
    WOORT_OPCODE_SUPER_MAPLEN,  /*_______________|___R_ONLY_S8___|___W_ONLY_S8___|_______X_______|_______X_______|  */
    WOORT_OPCODE_SUPER_STRLEN,  /*_______________|___R_ONLY_S8___|___W_ONLY_S8___|_______X_______|_______X_______|  */
    WOORT_OPCODE_SUPER_LDEXVECLEN, /*____________|__________W_ONLY_S16___________|_______X_______|__R_ONLY_C32___|  */
    WOORT_OPCODE_SUPER_LDEXMAPLEN, /*____________|__________W_ONLY_S16___________|_______X_______|__R_ONLY_C32___|  */
    WOORT_OPCODE_SUPER_LDEXSTRLEN, /*____________|__________W_ONLY_S16___________|_______X_______|__R_ONLY_C32___|  */
    WOORT_OPCODE_SUPER_VECEMPTY,  /*_____________|___R_ONLY_S8___|___W_ONLY_S8___|_______X_______|_______X_______|  */
    WOORT_OPCODE_SUPER_MAPEMPTY,  /*_____________|___R_ONLY_S8___|___W_ONLY_S8___|_______X_______|_______X_______|  */
    WOORT_OPCODE_SUPER_LDEXVECEMPTY, /*__________|__________W_ONLY_S16___________|_______X_______|__R_ONLY_C32___|  */
    WOORT_OPCODE_SUPER_LDEXMAPEMPTY, /*__________|__________W_ONLY_S16___________|_______X_______|__R_ONLY_C32___|  */
    WOORT_OPCODE_SUPER_LDIDSTEXADDI,  /*________N10______________|___R_ONLY_S8___|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_LDIDSTEXSUBI,  /*________N10______________|___R_ONLY_S8___|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_LDIDSTEXMULI,  /*________N10______________|___R_ONLY_S8___|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_LDIDSTEXADDR,  /*________N10______________|___R_ONLY_S8___|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_LDIDSTEXSUBR,  /*________N10______________|___R_ONLY_S8___|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_LDIDSTEXMULR,  /*________N10______________|___R_ONLY_S8___|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_BITOR,   /*_______________|__________R_ONLY_S16___________|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_BITAND,  /*_______________|__________R_ONLY_S16___________|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_BITXOR,  /*_______________|__________R_ONLY_S16___________|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_BITNOT,  /*_______________|___R_ONLY_S8___|___W_ONLY_S8___|_______X_______|_______X_______|  */
    WOORT_OPCODE_SUPER_BITSHL,  /*_______________|__________R_ONLY_S16___________|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_BITSHR,  /*_______________|__________R_ONLY_S16___________|_______X_______|_R_S16_|_W_S16_|  */
    WOORT_OPCODE_SUPER_BITASHR, /*_______________|__________R_ONLY_S16___________|_______X_______|_R_S16_|_W_S16_|  */
    
} woort_Opcode_SuperCode_t;