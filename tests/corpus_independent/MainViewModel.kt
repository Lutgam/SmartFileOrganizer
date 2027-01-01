class MainViewModel(private val repo: UserRepo) : ViewModel() {
    private val _uiState = MutableStateFlow(UiState())
    val uiState: StateFlow<UiState> = _uiState.asStateFlow()
    fun refresh() = viewModelScope.launch { repo.sync() }
}