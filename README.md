# implante coclear

## Codificación de la trama de datos

Version 1: 
 - Bit 15: siempre en 1 para esta trama y para cualquier electrodo ya que corresponde a la Trama B. 
 - Bits 14-11: número de electrodo. Teniendo cuatro bits disponibles, esta trama permitiría diferenciar hasta dieciséis electrodos distintos. 
 - Bits 10-1: amplitud del estímulo. Con diez bits de resolución, es posible obtener una buena precisión en la estimulación de cada electrodo asignado a cada banda. 
 - Bit 0: bit de paridad para chequear errores.

Version 2:
 - Bit 15: siempre en 1 para esta trama y para cualquier electrodo ya que corresponde a la Trama B. 
 - Bits 14-11: número de electrodo. Teniendo cuatro bits disponibles, esta trama permitiría diferenciar hasta dieciséis electrodos distintos. 
 - Bits 10-7: amplitud del estímulo. Con diez bits de resolución, es posible obtener una buena precisión en la estimulación de cada electrodo asignado a cada banda. 
 - Bit 0: bit de paridad para chequear errores.