// Fill out your copyright notice in the Description page of Project Settings.


#include "VM.h"
#include "Kismet/GameplayStatics.h"
#include "Algo/Reverse.h"
#include "Algo/LevenshteinDistance.h"

//LOG's Sprint5 Additions
#include "Engine/World.h"
#include "TimerManager.h"

DEFINE_LOG_CATEGORY(LogVM)

//FRegexPattern UVM::lineCheckerPattern = FRegexPattern(R"(^([A-Z]+)(( +([RP]\d+|-?\d+))+$))");
TMap<FString, FinstructionDefinition> UVM::instructionSet = TMap<FString, FinstructionDefinition>();

UVM::UVM() {

}

int UVM::readRegister(uint32 reg) {
	if (registers.IsValidIndex(reg)) return registers[reg];
	else raiseInterrupt(FString::Printf(TEXT("Register R%u does not exist on this machine. Available registers: R0 through R%u."), reg, maxReg ));
	return -1;
}

int UVM::readPort(uint8 port) {
	FPort* validPort = ports.Find(port);
	if (validPort) {
		if (((uint8)validPort->rwFlags & (uint8)EReadWriteEnable::read) == 0) {
			raiseInterrupt(FString::Printf(TEXT("Cannot read from P%d because it is a write-only port."), port));
			return -1;
		}
		stateChanged.Broadcast();
		if (validPort->myData.Num() > 0) return validPort->myData.Pop();
		raiseInterrupt(FString::Printf(TEXT("Cannot read from P%d because it contains no remaining values."), port));
		return -1;
	} else raiseInterrupt(FString::Printf(TEXT("Port P%d does not exist on this machine. Available ports: P0 through P%d."), port, maxPort));
	return -1;
}

int UVM::readOperand(FopperandValue op)
{
	switch (op.type)
	{
	case EopperandType::reg:
		return readRegister(op.value);
	case EopperandType::mem:
		UE_LOG(LogVM, Error, TEXT("Trying to read operand of type memory when memory has not been implemented!"));
		return -1;
	case EopperandType::port:
		return readPort(op.value);
	case EopperandType::value:
		return op.value;
	default:
		UE_LOG(LogVM, Error, TEXT("Trying to read operand of unknown type!"));
		return -1;
	}
}

void UVM::writeRegister(uint32 reg, int32 value) {
	if (registers.IsValidIndex(reg)) {
		registers[reg] = value;
		stateChanged.Broadcast();
	} else raiseInterrupt(FString::Printf(TEXT("Register R%u does not exist on this machine. Available registers: R0 through R%u."), reg, maxReg));
}

void UVM::writePort(uint8 port, int32 value) {
	FPort* validPort = ports.Find(port);
	if (validPort) {
		if (((uint8)validPort->rwFlags & (uint8)EReadWriteEnable::write) == 0) {
			raiseInterrupt(FString::Printf(TEXT("Cannot write to P%d because it is a read-only port."), port));
		}
		else {
			validPort->myData.Push(value);
			stateChanged.Broadcast();
		}
	} else raiseInterrupt(FString::Printf(TEXT("Port P%d does not exist on this machine. Available ports: P0 through P%d."), port, maxPort));
}

void UVM::writeValue(FopperandValue location, int32 value) {
	switch (location.type)
	{
	case EopperandType::reg:
		writeRegister(location.value, value);
		break;
	case EopperandType::mem:
		UE_LOG(LogVM, Error, TEXT("Trying to write value of type memory when memory has not been implemented!"));
		break;
	case EopperandType::port:
		writePort(location.value, value);
		break;
	case EopperandType::value:
		UE_LOG(LogVM, Warning, TEXT("Cannot write to a value!"));
		break;
	default:
		UE_LOG(LogVM, Error, TEXT("Trying to write value of unknown type!"));
		break;
	}
}

#define LOCTEXT_NAMESPACE "compileErrors"

bool UVM::verifyLine2(FString line, FcompiledInstruction& compiledInstruction, int32 lineNumber, TMap<FString, uint32>& labelMap, TMap<uint32, FString>& reverseLabelMap) {
	line = line.ToUpper().TrimStartAndEnd();

	if (line.IsEmpty()) {
		compiledInstruction.opCode = EopCode::empty;
		return true;
	}

	FString tokenBuf;
	tokenBuf.Reserve(256);
	EParseStateVM state = EParseStateVM::firstToken;
	int32 parameterStart = INDEX_NONE;
	FinstructionDefinition* validDef = nullptr;
	FString base;

	auto reportError = [&](const FText& message) {
		UE_LOG(LogVM, Warning, TEXT("Compile error on line %d (%s): %s"), lineNumber + 1, *line, *message.ToString());
		errorEvent.Broadcast(FCompileError(message, lineNumber));
	};

	auto addLabel = [&]() -> bool {
		if (tokenBuf.IsEmpty()) {
			reportError(LOCTEXT("emptyLabel", "A label name must appear before ':'."));
			return false;
		}

		if (labelMap.Contains(tokenBuf)) {
			reportError(FText::FormatNamed(
				LOCTEXT("duplicateLabel", "The label '{label}' has already been defined."),
				TEXT("label"), FText::FromString(tokenBuf)));
			return false;
		}

		labelMap.Add(tokenBuf, static_cast<uint32>(lineNumber));
		tokenBuf.Reset();
		return true;
		};

	auto resolveInstruction = [&]() -> bool {
		if (tokenBuf.IsEmpty()) {
			reportError(LOCTEXT("missingInstruction", "Expected an instruction."));
			return false;
		}

		base = tokenBuf;
		validDef = instructionSet.Find(base);

		if (!validDef) {
			int32 bestDistance = MAX_int32;
			FString bestMatch;

			for (const auto& pair : instructionSet) {
				const FString& command = pair.Key;
				const int32 distance = Algo::LevenshteinDistance(base, command);
				
				if (!pair.Value.getIsAvailable()) continue;

				if (distance < bestDistance) {
					bestDistance = distance;
					bestMatch = command;
				}
			}

			if (bestDistance <= 2) reportError(FText::FormatNamed(
				LOCTEXT("instructionDoesNotExistWSuggestion", "Unknown instruction '{instBase}'. Did you mean '{suggestion}'?"),
				TEXT("instBase"), FText::FromString(base),
				TEXT("suggestion"), FText::FromString(bestMatch)));
			else reportError(FText::FormatNamed(
				LOCTEXT("instructionDoesNotExist", "Unknown instruction '{instBase}'."),
				TEXT("instBase"), FText::FromString(base)));

			return false;
		}

		if (!validDef->getIsAvailable()) {
			if (validDef->isUnlocked) {
				reportError(FText::FormatNamed(LOCTEXT("instructionIsUnavailable", "The instruction '{instBase}' is not available in this level."), TEXT("instBase"), FText::FromString(base)));
			}
			else {
				reportError(FText::FormatNamed(
					LOCTEXT("instructionDoesNotExist", "Unknown instruction '{instBase}'."),
					TEXT("instBase"), FText::FromString(base)));
			}
			return false;
		}

		compiledInstruction.opCode = validDef->opCode;
		tokenBuf.Reset();
		return true;
		};

	for (int32 curPos = 0; curPos < line.Len() && state != EParseStateVM::parameters; curPos++) {
		const TCHAR curChar = line[curPos];

		switch (state) {
		case EParseStateVM::firstToken: {
			if (curChar >= 'A' && curChar <= 'Z') tokenBuf += curChar;
			else if (curChar == ':') {
				if (!addLabel()) return false;
				state = EParseStateVM::afterLabel;
			}
			else if (curChar == ' ') {
				if (!resolveInstruction()) return false;
				state = EParseStateVM::parameters;
				parameterStart = curPos + 1;
			}
			else {
				reportError(FText::FormatNamed(
					LOCTEXT("invalidFirstTokenCharacter", "'{character}' is not valid in an instruction or label name. Names may only contain letters A-Z."),
					TEXT("character"), FText::FromString(FString::Chr(curChar))));
				return false;
			}

			break;
		}

		case EParseStateVM::afterLabel: {
			if (curChar == ' ') break;

			if (curChar >= 'A' && curChar <= 'Z') {
				tokenBuf += curChar;
				state = EParseStateVM::instruction;
			}
			else {
				reportError(
					LOCTEXT("invalidCharacterAfterLabel", "Expected an instruction after the label, or the end of the line."));
				return false;
			}

			break;
		}

		case EParseStateVM::instruction: {
			if (curChar >= 'A' && curChar <= 'Z') tokenBuf += curChar;
			else if (curChar == ' ') {
				if (!resolveInstruction()) return false;
				state = EParseStateVM::parameters;
				parameterStart = curPos + 1;
			}
			else {
				reportError(FText::FormatNamed(
					LOCTEXT("invalidInstructionCharacter", "'{character}' is not valid in an instruction name. Instruction names may only contain letters A-Z."),
					TEXT("character"), FText::FromString(FString::Chr(curChar))));
				return false;
			}

			break;
		}

		case EParseStateVM::parameters:
			break;
		}
	}

	switch (state) {
	case EParseStateVM::firstToken:
		if (!resolveInstruction()) return false;
		break;

	case EParseStateVM::afterLabel:
		compiledInstruction.opCode = EopCode::empty;
		return true;

	case EParseStateVM::instruction:
		if (!resolveInstruction()) return false;
		break;

	case EParseStateVM::parameters:
		break;
	}

	TArray<FString> params;

	if (parameterStart != INDEX_NONE) line.Mid(parameterStart).ParseIntoArray(params, TEXT(" "), true);

	int32 counter = 0;
	FString curParam;
	TCHAR* end;
	TCHAR firstChar;

	if (params.Num() != validDef->params.Num()) {
		reportError(FText::FormatNamed(
			LOCTEXT("incorrectParamCount", "{base} expects {expectedCount} {expectedCount}|plural(one=parameter,other=parameters), but received {actualCount}. Expected syntax: {expected}"),
			TEXT("base"), FText::FromString(base),
			TEXT("expectedCount"), validDef->params.Num(),
			TEXT("actualCount"), params.Num(),
			TEXT("expected"), FText::FromString(validDef->toString())));
		return false;
	}

	static const FTextFormat notAnAddrFormat(
		LOCTEXT("notAnAddr", "Parameter {paramNum} of {base} must be a register or port address. '{got}' is invalid. Use R or P followed by a non-negative integer, such as R0 or P0.")
	);

	static const FTextFormat notAValueFormat(
		LOCTEXT("notAValue", "Parameter {paramNum} of {base} must be a literal integer. '{got}' is invalid. Examples: 42, 0 or -5.")
	);

	static const FTextFormat notAnAddrOrValueValueFormat(
		LOCTEXT("notAnAddrOrValueValue", "Parameter {paramNum} of {base} must be a register, port, or literal integer. '{got}' is invalid. Examples: R0, P0 or 42.")
	);

	static const FTextFormat notAnAddrOrValueAddrFormat(
		LOCTEXT("notAnAddrOrValueAddr", "Parameter {paramNum} of {base} contains an invalid register or port address: '{got}'. Use R or P followed by a non-negative integer, such as R0 or P0.")
	);

	static const FTextFormat integerOutOfRangeFormat(
		LOCTEXT("integerOutOfRange", "Parameter {paramNum} of {base}: '{got}' is outside the supported integer range of -2,147,483,648 to 2,147,483,647.")
	);

	static const FTextFormat portOutOfBoundsFormat(
		LOCTEXT("portOutOfBounds", "Parameter {paramNum}: '{got}' does not exist on this machine. Available ports: P0 through P{max}.")
	);

	static const FTextFormat regOutOfBoundsFormat(
		LOCTEXT("regOutOfBounds", "Parameter {paramNum}: '{got}' does not exist on this machine. Available registers: R0 through R{max}.")
	);

	static const FTextFormat addrNegFormat(
		LOCTEXT("addrNeg", "Parameter {paramNum}: Register and port IDs cannot be negative ('{got}').")
	);

	static const FTextFormat notALabelFormat(
		LOCTEXT("notALabel", "Parameter {paramNum} of {base} must be a label name. '{got}' is invalid. Label names may only contain letters A-Z. Example: LOOP.")
	);

	for (const Fparameter& expectedParam : validDef->params) {
		curParam = params[counter];
		const EparameterType type = expectedParam.type;

		switch (type) {
		case EparameterType::addr: {
			firstChar = curParam[0];

			if (firstChar != 'R' && firstChar != 'P') {
				reportError(FText::FormatNamed(
					notAnAddrFormat,
					TEXT("base"), FText::FromString(base),
					TEXT("paramNum"), counter + 1,
					TEXT("got"), FText::FromString(curParam)));

				return false;
			}

			const TCHAR* numberStart = *curParam + 1;
			const int64 parsedAddress = FCString::Strtoi64(numberStart, &end, 10);

			if (end == numberStart || *end != '\0') {
				reportError(FText::FormatNamed(
					notAnAddrFormat,
					TEXT("base"), FText::FromString(base),
					TEXT("paramNum"), counter + 1,
					TEXT("got"), FText::FromString(curParam)));

				return false;
			}

			if (parsedAddress < 0) {
				reportError(FText::FormatNamed(
					addrNegFormat,
					TEXT("paramNum"), counter + 1,
					TEXT("got"), FText::FromString(curParam)));
				return false;
			}

			const int64 address = parsedAddress;

			if (firstChar == 'R') {
				if (address > maxReg || address > MAX_int32) {
					reportError(FText::FormatNamed(
						regOutOfBoundsFormat,
						TEXT("paramNum"), counter + 1,
						TEXT("got"), FText::FromString(curParam),
						TEXT("max"), FText::FromString(FString::Printf(TEXT("%u"), maxReg))));
					return false;
				}
			}
			else {
				if (address > maxPort) {
					reportError(FText::FormatNamed(
						portOutOfBoundsFormat,
						TEXT("paramNum"), counter + 1,
						TEXT("got"), FText::FromString(curParam),
						TEXT("max"), FText::FromString(FString::FromInt(maxPort))));
					return false;
				}
			}

			if (!compiledInstruction.addParam(FopperandValue(firstChar, static_cast<int32>(address)))) return false;
			break;
		}

		case EparameterType::value: {
			const TCHAR* numberStart = *curParam;
			const int64 parsedValue = FCString::Strtoi64(numberStart, &end, 10);

			if (end == numberStart || *end != '\0') {
				reportError(FText::FormatNamed(
					notAValueFormat,
					TEXT("base"), FText::FromString(base),
					TEXT("paramNum"), counter + 1,
					TEXT("got"), FText::FromString(curParam)));

				return false;
			}

			if (parsedValue < MIN_int32 || parsedValue > MAX_int32) {
				reportError(FText::FormatNamed(
					integerOutOfRangeFormat,
					TEXT("base"), FText::FromString(base),
					TEXT("paramNum"), counter + 1,
					TEXT("got"), FText::FromString(curParam)));
				return false;
			}

			const int32 value = static_cast<int32>(parsedValue);

			if (!compiledInstruction.addParam(FopperandValue(EopperandType::value, value))) return false;
			break;
		}

		case EparameterType::label: {
			bool validLabel = !curParam.IsEmpty();

			for (const TCHAR character : curParam) {
				if (character < 'A' || character > 'Z') {
					validLabel = false;
					break;
				}
			}

			if (!validLabel) {
				reportError(FText::FormatNamed(
					notALabelFormat,
					TEXT("base"), FText::FromString(base),
					TEXT("paramNum"), counter + 1,
					TEXT("got"), FText::FromString(curParam)));
				return false;
			}

			const uint32 unsignedLineNumber = static_cast<uint32>(lineNumber);

			if (reverseLabelMap.Contains(unsignedLineNumber)) {
				reportError(
					LOCTEXT("multipleLabelParams", "An instruction cannot currently contain more than one label parameter."));
				return false;
			}

			reverseLabelMap.Add(unsignedLineNumber, curParam);
			break;
		}

		case EparameterType::addrOrValue: {
			firstChar = curParam[0];

			if (firstChar != 'R' && firstChar != 'P') {
				const TCHAR* numberStart = *curParam;
				const int64 parsedValue = FCString::Strtoi64(numberStart, &end, 10);

				if (end == numberStart || *end != '\0') {
					reportError(FText::FormatNamed(
						notAnAddrOrValueValueFormat,
						TEXT("base"), FText::FromString(base),
						TEXT("paramNum"), counter + 1,
						TEXT("got"), FText::FromString(curParam)));

					return false;
				}

				if (parsedValue < MIN_int32 || parsedValue > MAX_int32) {
					reportError(FText::FormatNamed(
						integerOutOfRangeFormat,
						TEXT("base"), FText::FromString(base),
						TEXT("paramNum"), counter + 1,
						TEXT("got"), FText::FromString(curParam)));
					return false;
				}

				const int32 value = static_cast<int32>(parsedValue);

				if (!compiledInstruction.addParam(FopperandValue(EopperandType::value, value))) return false;
			}
			else {
				const TCHAR* numberStart = *curParam + 1;
				const int64 parsedAddress = FCString::Strtoi64(numberStart, &end, 10);

				if (end == numberStart || *end != '\0') {
					reportError(FText::FormatNamed(
						notAnAddrOrValueAddrFormat,
						TEXT("base"), FText::FromString(base),
						TEXT("paramNum"), counter + 1,
						TEXT("got"), FText::FromString(curParam)));

					return false;
				}

				if (parsedAddress < 0) {
					reportError(FText::FormatNamed(
						addrNegFormat,
						TEXT("paramNum"), counter + 1,
						TEXT("got"), FText::FromString(curParam)));
					return false;
				}

				const int64 address = parsedAddress;

				if (firstChar == 'R') {
					if (address > maxReg || address > MAX_int32) {
						reportError(FText::FormatNamed(
							regOutOfBoundsFormat,
							TEXT("paramNum"), counter + 1,
							TEXT("got"), FText::FromString(curParam),
							TEXT("max"), FText::FromString(FString::Printf(TEXT("%u"), maxReg))));
						return false;
					}
				}
				else {
					if (address > maxPort) {
						reportError(FText::FormatNamed(
							portOutOfBoundsFormat,
							TEXT("paramNum"), counter + 1,
							TEXT("got"), FText::FromString(curParam),
							TEXT("max"), FText::FromString(FString::FromInt(maxPort))));
						return false;
					}
				}

				if (!compiledInstruction.addParam(FopperandValue(firstChar, static_cast<int32>(address)))) return false;
			}

			break;
		}

		default:
			UE_LOG(LogVM, Error, TEXT("Unhandled EparameterType in verifyLine2!"));
			return false;
		}

		counter++;
	}

	return true;
}

bool UVM::compileProgram(FString program, TArray<FcompiledInstruction>& instructions)
{
	if (program.TrimStartAndEnd().IsEmpty()) {
		UE_LOG(LogVM, Warning, TEXT("Compilation failed: program is empty."));
		errorEvent.Broadcast(FCompileError(LOCTEXT("emptyProgram", "Your program is empty."), 0));
		return false;
	}
	TArray<FString> lines;
	instructions.Reset();
	instructions.SetNum(program.ParseIntoArrayLines(lines));
	uint32 counter = 0;
	TMap<FString, uint32> labelMap;
	TMap<uint32, FString> reverseLabelMap;
	for (FString line : lines) {
		if (!verifyLine2(line, instructions[counter], counter, labelMap, reverseLabelMap)) return false;
		counter++;
	}

	for (const auto& pair : reverseLabelMap) {
		const uint32 lineNum = pair.Key;
		const FString& label = pair.Value;
		if (labelMap.Contains(label)) {
			instructions[lineNum].addParam(FopperandValue(EopperandType::value, labelMap[label]));
		}
		else {
			UE_LOG(LogVM, Warning, TEXT("Compile error on line %u: Label '%s' has not been defined."), lineNum + 1, *label);
			errorEvent.Broadcast(FCompileError(FText::FormatNamed(LOCTEXT("labelNotExist", "The label '{label}' has not been defined."), TEXT("label"), FText::FromString(label)), lineNum));
			return false;
		}
	}

	return true;
}

#undef LOCTEXT_NAMESPACE

bool UVM::executeInstruction(FcompiledInstruction& instruction)
{
	// Check in 64-bit arithmetic before narrowing to the machine's signed 32-bit value.
	auto writeArithmeticResult = [&](const TCHAR* name, FopperandValue destination, int64 result) -> bool {
		if (result < MIN_int32 || result > MAX_int32) {
			raiseInterrupt(FString::Printf(TEXT("Integer overflow: %s produced %lld. The result is outside the supported integer range of -2,147,483,648 to 2,147,483,647."), name, static_cast<long long>(result)));
			return false;
		}
		writeValue(destination, static_cast<int32>(result));
		return !interrupt;
	};

	// A port read consumes a value. Always evaluate sources from left to right.
	// Reads that succeeded before an error are intentionally not rolled back.
	switch (instruction.opCode)
	{
	case EopCode::add: {
		const int32 firstValue = readOperand(instruction.op1);
		if (interrupt) return false;
		const int32 secondValue = readOperand(instruction.op2);
		if (interrupt) return false;
		return writeArithmeticResult(TEXT("ADD"), instruction.op3, static_cast<int64>(firstValue) + static_cast<int64>(secondValue));
	}
	case EopCode::sub: {
		const int32 firstValue = readOperand(instruction.op1);
		if (interrupt) return false;
		const int32 secondValue = readOperand(instruction.op2);
		if (interrupt) return false;
		return writeArithmeticResult(TEXT("SUB"), instruction.op3, static_cast<int64>(firstValue) - static_cast<int64>(secondValue));
	}
	case EopCode::mul: {
		const int32 firstValue = readOperand(instruction.op1);
		if (interrupt) return false;
		const int32 secondValue = readOperand(instruction.op2);
		if (interrupt) return false;
		return writeArithmeticResult(TEXT("MUL"), instruction.op3, static_cast<int64>(firstValue) * static_cast<int64>(secondValue));
	}
	case EopCode::mov: {
		const int32 value = readOperand(instruction.op1);
		if (interrupt) return false;
		writeValue(instruction.op2, value);
		break;
	}
	case EopCode::neg: {
		const int32 value = readOperand(instruction.op1);
		if (interrupt) return false;
		return writeArithmeticResult(TEXT("NEG"), instruction.op1, -static_cast<int64>(value));
	}
	case EopCode::gt:
	case EopCode::lt:
	case EopCode::gte:
	case EopCode::lte:
	case EopCode::eq: {
		const int32 firstValue = readOperand(instruction.op1);
		if (interrupt) return false;
		const int32 secondValue = readOperand(instruction.op2);
		if (interrupt) return false;
		bool shouldJump = false;
		switch (instruction.opCode) {
		case EopCode::gt:  shouldJump = firstValue > secondValue; break;
		case EopCode::lt:  shouldJump = firstValue < secondValue; break;
		case EopCode::gte: shouldJump = firstValue >= secondValue; break;
		case EopCode::lte: shouldJump = firstValue <= secondValue; break;
		case EopCode::eq:  shouldJump = firstValue == secondValue; break;
		default: break;
		}
		if (shouldJump) {
			const int32 target = readOperand(instruction.op3);
			if (interrupt) return false;
			pc = target;
		}
		stateChanged.Broadcast();
		break;
	}
	case EopCode::jmp: {
		const int32 target = readOperand(instruction.op1);
		if (interrupt) return false;
		pc = target;
		stateChanged.Broadcast();
		break;
	}
	default:
		UE_LOG(LogVM, Error, TEXT("Unhandled opcode: %d."), static_cast<int32>(instruction.opCode));
		return false;
	}
	return !interrupt;
}

void UVM::registerInstruction(FinstructionDefinition newInstruction) {
	FinstructionDefinition* validDef = instructionSet.Find(newInstruction.base);
	if (validDef) {
		UE_LOG(LogVM, Error, TEXT("Could not register instruction %s: base %s is already registered."), *newInstruction.toString(), *validDef->base);
	}
	else {
		instructionSet.Add(newInstruction.base, newInstruction);
	}
}

void UVM::resetInstructionSet() {
	instructionSet.Reset();
}

void UVM::raiseInterrupt(const FString& debugMessage) {
	UE_LOG(LogVM, Warning, TEXT("%s"), *debugMessage);
	interrupt = true;
	runtimeErrorEvent.Broadcast(FRuntimeError(FText::FromString(debugMessage)));
}

TArray<int32> UVM::getPort(uint8 port)
{
	FPort* validPort = ports.Find(port);
	if (validPort) return validPort->myData;
	else UE_LOG(LogVM, Error, TEXT("Could not find port %d"), port);
	return TArray<int32>();
}

FPort UVM::getPortFull(uint8 port)
{
	FPort* validPort = ports.Find(port);
	if (validPort) return *validPort;
	else UE_LOG(LogVM, Error, TEXT("Could not find port %d"), port);
	return FPort();
}

int32 UVM::getRegister(int32 reg)
{
	return readRegister(reg);
}

bool UVM::runProgram(FString program)
{
	if (!compileProgram(program, curProgram)) return false;
	runningProgram = true;
	ranWithoutErrors = true;
	pc = 0;
	//LOG's Sprint5 Additions
	stepCount = 0;
	unPauseProgram();
	return true;
}

void UVM::unPauseProgram() {
	interrupt = false;
	GetWorld()->GetTimerManager().SetTimer(stepTimer, this, &UVM::programRunner, runSpeed);
}

//LOG's Sprint5 Additions
void UVM::programRunner()
{
	if (interrupt || !runningProgram) return;

	// stepProgram may stop execution and broadcast programEnded.
	// That Blueprint event can immediately start the next test.
	// Don't continue processing the old test if stepping returned false.
	if (!stepProgram()) return;

	if (interrupt || !runningProgram) return;

	if (curProgram.IsValidIndex(pc))
	{
		if (UWorld* World = GetWorld())
		{
			World->GetTimerManager().SetTimer(
				stepTimer, this, &UVM::programRunner, runSpeed);
		}
	}
	else
	{
		stopProgram();
	}
}

bool UVM::stepProgram() {
	if (!ranWithoutErrors) return false;
	interrupt = false;
	if (!runningProgram) return false;
	if (!curProgram.IsValidIndex(pc)) {
		stopProgram();
		return false;
	}
	while (curProgram[pc].opCode == EopCode::empty) {
		if (!curProgram.IsValidIndex(++pc)) {
			stopProgram();
			return false;
		}
	}
	if (stepCount >= loopDetectionLimit) {
		ranWithoutErrors = false;
		raiseInterrupt(FString::Printf(TEXT("Execution stopped after %u instructions. Your program may contain an infinite loop or may be taking too long to finish."), loopDetectionLimit));
		stopProgram();
		return false;
	}
	if (!executeInstruction(curProgram[pc++])) {
		ranWithoutErrors = false;
		stopProgram();
		return false;
	}
	stepCount++;
	steppedEvent.Broadcast();
	stateChanged.Broadcast();
	return true;
}
//LOG's Sprint5 Additions
void UVM::pauseProgram() {
	if (!runningProgram) return;

	interrupt = true;

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(stepTimer);
	}
}

//LOG's Sprint5 Additions
void UVM::stopProgram() {
	if (isStopped()) return;

	interrupt = true;
	runningProgram = false;

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(stepTimer);
	}

	FProgramResults results;
	results.ports = ports;
	results.ranWithoutErrors = ranWithoutErrors;
	results.stepsTaken = stepCount;

	// Preserve pc, stepCount, registers, and ports for inspection.
	// Reset Machine clears them when the player retries.
	programEnded.Broadcast(results);
}

const bool UVM::isPaused() {
	return !stepTimer.IsValid() && !isStopped();
}

const bool UVM::isStopped() {
	return !runningProgram;
}

const int UVM::getStepCount()
{
	return stepCount;
}

const int UVM::getPC()
{
	return pc;
}

void UVM::getAllCommandNames(TArray<FString>& commandNames, bool filterLocked)
{
	if (!filterLocked) instructionSet.GetKeys(commandNames);
	else {
		for (const auto& pair : instructionSet) {
			const FString& key = pair.Key;
			const FinstructionDefinition& value = pair.Value;
			if (value.isUnlocked) commandNames.Add(key);
		}
	}
}

void UVM::getAllCommands(TArray<FinstructionDefinition>& commandDatas, bool filterLocked)
{
	if (!filterLocked) instructionSet.GenerateValueArray(commandDatas);
	else {
		for (const auto& pair : instructionSet) {
			const FString& key = pair.Key;
			const FinstructionDefinition& value = pair.Value;
			if (value.isUnlocked) commandDatas.Add(value);
		}
	}
}

FinstructionDefinition UVM::getCommand(FString name)
{
	return instructionSet[name];
}

bool UVM::unlockInstruction(FString toUpdate)
{
	FinstructionDefinition* inst = instructionSet.Find(toUpdate);
	if (inst) {
		if (inst->isUnlocked) {
			UE_LOG(LogVM, Warning, TEXT("Warning instruction %s is already unlocked!"), *(inst->base));
			return false;
		}
		inst->isUnlocked = true;
		return true;
	}
	else {
		UE_LOG(LogVM, Warning, TEXT("%s has not been registered yet, cannot unlock it."), *toUpdate);
		return false;
	}
}

bool UVM::setInstructionActive(FString toUpdate, bool newActive)
{
	FinstructionDefinition* inst = instructionSet.Find(toUpdate);
	if (inst) {
		if (inst->isActive == newActive) {
			UE_LOG(LogVM, Warning, TEXT("Setting active state for instruction %s to %s creates no change!"), *(inst->base), newActive ? TEXT("active") : TEXT("inactive"));
			return false;
		}
		inst->isActive = newActive;
		return true;
	}
	else {
		UE_LOG(LogVM, Warning, TEXT("%s has not been registered yet, cannot update its active state."), *toUpdate);
		return false;
	}
}

void UVM::setRunSpeed(float secondsPerInstruction) {
	if (secondsPerInstruction <= 0) {
		UE_LOG(LogVM, Error, TEXT("secondsPerInstruction must be greater than 0!"));
	}
	else {
		runSpeed = secondsPerInstruction;
	}
}

void UVM::resetMachine(int32 _maxReg, int32 _maxPort, TArray<FportDataLoader> preLoadedPorts)
{
	//LOG's Sprint5 Additions
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(stepTimer);
	}
	maxReg = _maxReg;
	maxPort = _maxPort;
	registers = TArray<int32>();
	registers.SetNumZeroed(maxReg + 1);
	ports.Reset();
	for (uint8 i = 0; i < _maxPort + 1; i++) ports.Add(i, FPort());
	for (const FportDataLoader& data : preLoadedPorts) {
		ports[data.portNumber] = data.data;
		Algo::Reverse(ports[data.portNumber].myData);
	}
	interrupt = false;
	pc = 0;
	stepCount = 0;
	ranWithoutErrors = true;
	runningProgram = false;
	stateChanged.Broadcast();
}

void UVM::testRunProgram() {
	TArray<FportDataLoader> preLoadedPorts;
	preLoadedPorts.Add(FportDataLoader(0, FPort({2,2}, (uint8)EReadWriteEnable::readWrite)));
	resetMachine(0, 1, preLoadedPorts);
	runProgram("ADD P0 P0 P1");
}