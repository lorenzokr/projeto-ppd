# Projeto PPD

Projeto da disciplina de Programação Paralela e Distribuída.

## Estrutura

- `dados/` - arquivos de entrada grandes (`.csv`) gerados localmente; ignorados pelo Git
- `saidas/` - resultados/saídas geradas; ignorados pelo Git
- `scratch/` - arquivos locais temporários/chaves não versionadas; ignorado pelo Git
- `merge_mpi/` - implementação Merge Sort com MPI
- `merge_openmp/` - implementação Merge Sort com OpenMP
- `radix_openmp/` - implementação Radix Sort com OpenMP
- `*.py`, `*.c` na raiz - experimentos e implementações de Sudoku/outros testes

## Dados

Os arquivos `.csv` de entrada/saída são grandes e não devem ser versionados. Coloque-os em `dados/` ou gere-os com os geradores disponíveis, por exemplo:

```bash
./gerador_vetores 10
```

## Observações

- Binários/objetos compilados são ignorados pelo `.gitignore`.
- Chaves locais e arquivos de scratch ficam em `scratch/`.
