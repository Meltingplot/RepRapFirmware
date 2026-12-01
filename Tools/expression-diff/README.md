# Expression evaluator differential test (RRF side)

DSF's unit tests run against a fake firmware with its own expression evaluator
(`src/UnitTests/FakeFirmware/FakeExpressionEvaluator.cs` in DuetSoftwareFramework). This tool evaluates the same expressions with RRF's
real `ExpressionParser` and prints one line per expression. DSF checks in that output, and its test
`FakeExpressionEvaluatorDiffTests` compares the fake with it line by line. DSF's CI does not build RRF.

## Build and run (WSL, g++ 13)

```
make                                  # same as make -C ../expression-fuzz build/expression-diff
../expression-fuzz/build/expression-diff [-parse] [<file>]
```

DSF's `src/UnitTests/FakeFirmware/ExpressionDiff/regenerate.sh` builds the tool in the RRF submodule and regenerates the expected
output of all corpora.

## What runs

`build/expression-diff` is the expression-fuzz target (`../expression-fuzz/README.md`, "What is real and what is played") with
`expression_diff.inc` as its `main` instead of the fuzz driver. It uses the same real RRF and RRFLibraries code, the same played object
model, variables and G-code buffer, and the same stack model. The objects are built as their own variant `diff`, with two flags that
bring the host closer to the board:

- `-fsingle-precision-constant`, as in the board build (`Makefiles/Duet3_MB6HC.mk:121`). It makes `RadiansToDegrees`
  (`src/RepRapFirmware.h:637`) a float division, so `degrees(0.00017)` gives `0.009740282` as on the board and not the host's
  `0.009740283`. It also makes the constant `0.00001` of `FormattedPrinter::PrintFloat` (RRFLibraries
  `src/General/SafeVsnprintf.cpp:461`) a float.
- `target_printf.h`, which gives `PRIu64` the board's `"llu"`. With glibc's `"lu"`, RRFLibraries' printf reads only 32 bits, so a
  Uint64 such as `job.file.size` would be printed wrong.

## Output

For each expression (empty lines and lines that start with `//` are skipped):

- `<type> <text>`: the value of `Parse(true)` and `CheckForExtraCharacters()`, as the SBC interface evaluates an expression
  (`src/SBC/SbcInterface.cpp:817-819`).
  - `<text>` is `ExpressionValue::AppendAsString` without quotes, as echo (`src/GCodes/GCodeBuffer/StringParser.cpp:968`) and a `{...}` string
    parameter (`StringParser.cpp:1675`) convert a value to text.
  - `<type>` is one of `null`, `bool`, `char`, `int`, `uint`, `uint64`, `float(<digits>)`, `string`, `array` or `object`.
    - `<digits>` is `ExpressionValue::param`, the digit count that `GetFloatFormatString` uses and that
      `DataTransfer::WriteEvaluationResult` sends to DSF (`src/SBC/DataTransfer.cpp:1740-1745`).
    - `string` covers CString and HeapString, and `array` covers HeapArray and ObjectModelArray.
- `error <message>`: the `GCodeException`, as `GetMessage` writes it without a G-code buffer. This is the text that the SBC interface
  sends back (`SbcInterface.cpp:848-853`). The parser gets column -1, as in the SBC interface, so the message has no column.
- With `-parse`: `Parse(false)` and `CheckForExtraCharacters()`, so the line is `parsed` or `error <message>`.

## Shared setup

Every expression starts from the same state. DSF's test (`FakeExpressionEvaluatorDiffTests.HarnessContext`) gives the fake the same
values.

- Global variables and `job.file.customInfo`: from `Initialise()` in `../expression-fuzz/expression_fuzz.cpp`.
- Local variables and parameters: reset before every expression by `SetUpBuffer()` in the same file.
- `iterations` 2, `line` 42, `result` 1 (the last result was a warning), `input` 1.
- The object model: the tables in `expression_fuzz.cpp`.

## Host caveats

- **Transcendental functions.** `sin`, `exp`, `pow` and the others come from the host's glibc libm, not newlib. The last bit of a
  result may differ from the board.
- **`random()`.** It uses the target's LCG `random32` (`expression_fuzz.cpp:126`), not the board's generator. Only `random(1)` is
  board-independent.
- **Stack.** The board stack budget is the stack model's (`FUZZ_STACK_BYTES`, default 4096). How deep the nesting goes before
  "Expression nesting too deep" therefore follows the model, not a measured board.
- **The fake has no stack model.** DSF's corpus therefore has no deep nesting.
