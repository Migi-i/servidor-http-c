const elemento = document.getElementById("hora");
if (elemento) {
  elemento.textContent = new Date().toLocaleTimeString("pt-BR");
}
