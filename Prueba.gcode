G21          ; Unidades en mm
G90          ; Coordenadas absolutas

; Define el avance modal de 5500 mm/min y mueve a X=100 mm. Los G1 siguientes conservan el mismo avance.
G1 X100 F5500
G1 X0 
G1 X100 
G1 X0 
G1 X100 
G1 X0 
G1 X100 
G1 X0 
G1 X100 
G1 X0 
; Termina en X=50 mm. El fin del archivo cierra el programa.
G1 X50