@echo off
rem Лаунчер мока UI 3.x (data32/): задаёт UI_DIR и зовёт mock_server.js.
rem Нужен там, где переменную окружения передать нельзя (background-процессы
rem килевых харнессов нередко подменяют аргументы node полным путём скрипта).
set UI_DIR=data32
node tools\mock_server.js