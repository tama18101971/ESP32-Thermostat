@echo off
rem Лаунчер мока UI 2.x (data/): задаёт UI_DIR и зовёт mock_server.js.
rem Нужен там, где переменную окружения передать нельзя (background-процессы
rem килевых харнессов нередко подменяют аргументы node полным путём скрипта).
set UI_DIR=data
node tools\mock_server.js